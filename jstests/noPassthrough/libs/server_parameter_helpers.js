import {DiscoverTopology} from "jstests/libs/discover_topology.js";
import {FixtureHelpers} from "jstests/libs/fixture_helpers.js";
/**
 * Contains helper functions for testing server parameters on start up and via get/setParameter.
 */

/**
 * Takes a server connection 'conn' and server parameter 'field' and calls getParameter on the
 * connection to retrieve the current setting of that server parameter.
 */
export function getParameter(conn, field) {
    return getParameters(conn, [field])[field];
}

/**
 * Retrieves the current setting of every server parameter named in 'fields' with a single
 * getParameter call, and returns them keyed by parameter name. The result can be passed straight
 * back to setParameters to restore the originals.
 */
export function getParameters(conn, fields) {
    let q = {getParameter: 1};
    for (const field of fields) {
        q[field] = 1;
    }

    let ret = assert.commandWorked(conn.getDB("admin").runCommand(q));
    return Object.fromEntries(fields.map((field) => [field, ret[field]]));
}

/**
 * Calls setParameter on 'conn' server connection, setting server parameter 'field' to 'value'.
 */
export function setParameter(conn, field, value) {
    let cmd = {setParameter: 1};
    cmd[field] = value;
    return setParameters(conn, {[field]: value});
}

export function setParameters(conn, paramsToSet) {
    return conn.adminCommand({setParameter: 1, ...paramsToSet});
}

/**
 * Helper for setting a server parameter on all non-config-server hosts.
 */
export function setParameterOnAllNonConfigNodes(conn, field, value) {
    assert(
        !(TestData.addRemoveShard || TestData.hasRandomShardsAddedRemoved),
        "Cannot safely execute setParameterOnAllNonConfigNodes in a test suite where the cluster " +
            "topology is unstable (e.g., shards are being added or removed). Please add the " +
            "assumes_stable_shard_list tag to the test to exclude it from this specific suite.",
    );
    const hostList = DiscoverTopology.findNonConfigNodes(conn);
    for (let host of hostList) {
        const hostConn = new Mongo(host);
        assert.commandWorked(setParameter(hostConn, field, value));
    }
}

export function setParametersOnAllNonConfigNodes(conn, paramsToSet) {
    assert(
        !(TestData.addRemoveShard || TestData.hasRandomShardsAddedRemoved),
        "Cannot safely execute setParametersOnAllNonConfigNodes in a test suite where the " +
            "cluster topology is unstable (e.g., shards are being added or removed). Please add " +
            "the assumes_stable_shard_list tag to the test to exclude it from this specific suite.",
    );
    const hostList = DiscoverTopology.findNonConfigNodes(conn);
    for (let host of hostList) {
        const hostConn = new Mongo(host);
        assert.commandWorked(setParameters(hostConn, paramsToSet));
    }
}

/**
 * Commits and clears any transaction the multi_stmt_txn passthrough override has pending on the
 * caller's connection. That override tracks pending transaction operations in shell-global state
 * and force-commits them on whatever connection the next transaction-incompatible command arrives
 * on (see setupTransactionCommand in network_error_and_txn_override.js). The per-node setParameter
 * commands issued by runWithParamsAllNonConfigNodes run on direct node connections, so without
 * this flush a pending commit would be misdirected to a shard node and fail with
 * NoSuchTransaction or NotWritablePrimary. ping does not support transactions, so it triggers the
 * commit on the correct connection; afterwards the per-node commands pass through untouched. A
 * best-effort flush is enough: if the caller's connection is unreachable there is nothing pending
 * to commit on it.
 */
function flushPendingTxnOnCallerConn(db) {
    if (!TestData.networkErrorAndTxnOverrideConfig?.wrapCRUDinTransactions) {
        return;
    }
    try {
        assert.commandWorked(db.adminCommand({ping: 1}));
    } catch (e) {
        if (!isNetworkError(e)) {
            throw e;
        }
        jsTest.log.info("Skipping pending-transaction flush on unreachable caller connection", {
            error: tojson(e),
        });
    }
}

/**
 * Restores parameters on a single host in reverse application order so any intra-node parameter
 * dependencies unwind cleanly. fn() may have stopped or restarted the node, so this opens a fresh
 * connection instead of reusing one from when the parameters were captured, and skips the host if
 * it is no longer reachable.
 */
function restoreParamsOnNode(host, priorValues) {
    let node;
    let currentParam;
    try {
        node = new Mongo(host);
        for (const [name, value] of Object.entries(priorValues).reverse()) {
            currentParam = name;
            assert.commandWorked(node.adminCommand({setParameter: 1, [name]: value}));
        }
    } catch (e) {
        // There is nothing to restore on a host that is unreachable or shutting down. Other
        // command failures should still fail the test.
        if (!isNetworkError(e) && !ErrorCodes.isShutdownError(e?.code)) {
            throw e;
        }
        jsTest.log.info("Skipping restore on unreachable or shutting-down node", {
            host,
            param: currentParam,
            error: tojson(e),
        });
    } finally {
        node?.close();
    }
}

/**
 * Temporarily sets each server parameter in 'paramsToSet' on every non-config node in the cluster,
 * invokes 'fn()', and restores each node to its own prior values before returning (even if 'fn()'
 * throws). Prior values are captured and restored per node because nodes (e.g. mongos vs. shards)
 * can start with different settings.
 *
 * Requires a stable shard list (assumes_stable_shard_list) and forbids including 'setParameter' in
 * 'paramsToSet'. Restores reconnect per host and skip nodes that are no longer reachable.
 */
export function runWithParamsAllNonConfigNodes(db, paramsToSet, fn) {
    assert(
        !(TestData.addRemoveShard || TestData.hasRandomShardsAddedRemoved),
        "Cannot safely execute runWithParamsAllNonConfigNodes in a test suite where the cluster " +
            "topology is unstable (e.g., shards are being added or removed). Please add the " +
            "assumes_stable_shard_list tag to the test to exclude it from this specific suite.",
    );
    const fields = Object.keys(paramsToSet);
    assert(!fields.includes("setParameter"), "paramsToSet must not include setParameter");

    // The capture/set loop below issues commands on direct per-node connections; make sure no
    // multi_stmt_txn override transaction is pending on the caller's connection first.
    flushPendingTxnOnCallerConn(db);

    const nodeStates = [];
    try {
        for (const host of DiscoverTopology.findNonConfigNodes(db.getMongo())) {
            // fn() may stop or restart this node, invalidating any connection opened here.
            // Remember the host instead and reconnect for the restore.
            const state = {host, priorValues: {}};
            nodeStates.push(state);
            const node = new Mongo(host);
            try {
                // setParameter reports the previous value only when a single parameter is set, so
                // set them one at a time. Taking the prior value from the same command that changes
                // it keeps each node's restore independent of the values on any other node.
                for (const [name, value] of Object.entries(paramsToSet)) {
                    const response = assert.commandWorked(
                        node.adminCommand({setParameter: 1, [name]: value}),
                    );
                    if (response.hasOwnProperty("was")) {
                        state.priorValues[name] = response.was;
                    }
                }
            } finally {
                node.close();
            }
        }
        return fn();
    } finally {
        // Restore each node to the value it actually had, even if fn() throws.
        restoreParamsOnAllNodes(db, nodeStates);
    }
}

/**
 * Restores every node's captured parameter values. Nodes are independent, so they are restored in
 * capture order while parameters within each node are restored in reverse order. fn() may have left
 * a multi_stmt_txn override transaction pending on the caller's connection; commit it there before
 * touching per-node connections (see flushPendingTxnOnCallerConn).
 */
function restoreParamsOnAllNodes(db, nodeStates) {
    flushPendingTxnOnCallerConn(db);
    for (const {host, priorValues} of nodeStates) {
        restoreParamsOnNode(host, priorValues);
    }
}

/**
 * Helper for validation testing of server parameters with numeric values.
 *
 * Tests server parameter 'parameterName'. Will run startup tests if 'isStartupParameter' is true;
 * and setParameter tests if 'isRuntimeParameter' is true. Tests lower and upper bound of the server
 * parameter if 'hasLowerBound' and 'hasUpperBound' are true, respectively; otherwise
 * 'lowerOutOfBounds' and 'upperOutOfBounds' are ignored. 'defaultValue' is checked on startup.
 * 'nonDefaultValidValue' defines a safe setting to ensure a non-default setting is successful.
 *
 * 'lowerOutOfBounds' and 'upperOutOfBounds' should be the invalid values below and above the lowest
 * and highest valid values, respectively.
 */
export function testNumericServerParameter(
    parameterName,
    isStartupParameter,
    isRuntimeParameter,
    defaultValue,
    nonDefaultValidValue,
    hasLowerBound,
    lowerOutOfBounds,
    hasUpperBound,
    upperOutOfBounds,
) {
    jsTest.log(
        "Checking that '" + parameterName + "' defaults to '" + defaultValue + "' on startup",
    );
    let conn1 = MongoRunner.runMongod({});
    assert(conn1);
    assert.eq(getParameter(conn1, parameterName), defaultValue);

    if (isRuntimeParameter) {
        jsTest.log(
            "Checking that '" +
                parameterName +
                "' can be set at runtime to '" +
                nonDefaultValidValue +
                "'",
        );
        assert.commandWorked(setParameter(conn1, parameterName, nonDefaultValidValue));
        assert.eq(getParameter(conn1, parameterName), nonDefaultValidValue);

        if (hasLowerBound) {
            jsTest.log(
                "Checking that '" +
                    parameterName +
                    "' cannot be set below bounds to '" +
                    lowerOutOfBounds +
                    "'",
            );
            assert.commandFailedWithCode(
                setParameter(conn1, parameterName, lowerOutOfBounds),
                ErrorCodes.BadValue,
            );
            assert.eq(getParameter(conn1, parameterName), nonDefaultValidValue);
        }

        if (hasUpperBound) {
            jsTest.log(
                "Checking that '" +
                    parameterName +
                    "' cannot be set above bounds to '" +
                    upperOutOfBounds +
                    "'",
            );
            assert.commandFailedWithCode(
                setParameter(conn1, parameterName, upperOutOfBounds),
                ErrorCodes.BadValue,
            );
            assert.eq(getParameter(conn1, parameterName), nonDefaultValidValue);
        }
    }

    MongoRunner.stopMongod(conn1);

    if (isStartupParameter) {
        jsTest.log(
            "Checking that '" +
                parameterName +
                "' can be set to '" +
                nonDefaultValidValue +
                "' on startup",
        );
        let conn2 = MongoRunner.runMongod({
            setParameter: parameterName + "=" + nonDefaultValidValue,
        });
        assert(conn2);
        assert.eq(getParameter(conn2, parameterName), nonDefaultValidValue);
        MongoRunner.stopMongod(conn2);

        if (hasLowerBound) {
            jsTest.log(
                "Checking that '" +
                    parameterName +
                    "' cannot be set below bounds to '" +
                    lowerOutOfBounds +
                    "' on startup",
            );
            assert.throws(
                () => MongoRunner.runMongod({setParameter: parameterName + "=" + lowerOutOfBounds}),
                [],
                "expected mongod to fail to startup with an invalid '" +
                    parameterName +
                    "'" +
                    " server parameter setting '" +
                    lowerOutOfBounds +
                    "'.",
            );
        }

        if (hasUpperBound) {
            jsTest.log(
                "Checking that '" +
                    parameterName +
                    "' cannot be set above bounds to '" +
                    upperOutOfBounds +
                    "' on startup",
            );
            let conn4 = MongoRunner.runMongod({
                setParameter: parameterName + "=" + upperOutOfBounds,
            });
            assert.eq(
                null,
                conn4,
                "expected mongod to fail to startup with an invalid '" +
                    parameterName +
                    "'" +
                    " server parameter setting '" +
                    upperOutOfBounds +
                    "'.",
            );
        }
    }
}
