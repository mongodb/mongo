/*
 * Helpers for running a function with query knobs and/or failpoints temporarily set.
 */
import {FixtureHelpers} from "jstests/libs/fixture_helpers.js";

function runSetParamCommand(adminDb, knobToVal) {
    FixtureHelpers.runCommandOnAllShards({db: adminDb, cmdObj: {setParameter: 1, ...knobToVal}});
}

function runSetFailpointCommand(adminDb, fpName, fpMode) {
    FixtureHelpers.runCommandOnAllShards({
        db: adminDb,
        cmdObj: {configureFailPoint: fpName, mode: fpMode},
    });
}

/**
 * Commits and clears any transaction the multi_stmt_txn passthrough override has pending on the
 * caller's connection. That override tracks pending transaction operations in shell-global state
 * and force-commits them on whatever connection the next transaction-incompatible command arrives
 * on (see setupTransactionCommand in network_error_and_txn_override.js). The per-node
 * getParameter/setParameter/configureFailPoint commands issued by runWithKnobs run on direct node
 * connections, so without this flush a pending commit would be misdirected to a shard node and
 * fail with NoSuchTransaction or NotWritablePrimary. ping does not support transactions, so it
 * triggers the commit on the correct connection; afterwards the per-node commands pass through
 * untouched. A best-effort flush is enough: if the caller's connection is unreachable there is
 * nothing pending to commit on it.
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
 * Reads the current values of 'knobNames' and 'failPointNames' on a single node, then closes the
 * per-node connection opened by mapOnEachShardNode. Storing the host instead of holding the
 * connection across fn() lets restoreNodeSettings reconnect if fn() stops or restarts the node.
 */
function captureNodeSettings(nodeDb, getParamObj, knobNames, failPointNames) {
    const conn = nodeDb.getMongo();
    const host = conn.host;
    const isGRPC = conn.isGRPC();
    try {
        const getParamResult = assert.commandWorked(nodeDb.runCommand(getParamObj));
        const priorKnobSettings = {};
        for (const key of knobNames) {
            priorKnobSettings[key] = getParamResult[key];
        }
        const priorFailPointModes = {};
        for (const fpName of failPointNames) {
            // Mode is a 1 or 0 for on or off failpoint status.
            const priorMode = getParamResult[`failpoint.${fpName}`];
            priorFailPointModes[fpName] = priorMode && priorMode.mode ? "alwaysOn" : "off";
        }
        return {host, isGRPC, priorKnobSettings, priorFailPointModes};
    } finally {
        conn.close();
    }
}

/**
 * Restores a single host's captured knobs and failpoints. fn() may have stopped or restarted the
 * node, so this opens a fresh connection instead of reusing one from capture time and skips the
 * host if it is no longer reachable.
 */
function restoreSettingsOnNode(
    {host, isGRPC, priorKnobSettings, priorFailPointModes},
    knobNames,
    failPointNames,
) {
    let node;
    try {
        node = new Mongo(host, undefined, {gRPC: isGRPC});
        if (knobNames.length > 0) {
            assert.commandWorked(node.adminCommand({setParameter: 1, ...priorKnobSettings}));
        }
        for (const fpName of failPointNames) {
            assert.commandWorked(
                node.adminCommand({
                    configureFailPoint: fpName,
                    mode: priorFailPointModes[fpName],
                }),
            );
        }
    } catch (e) {
        // There is nothing to restore on a host that is unreachable or shutting down. Other
        // command failures should still fail the test.
        if (!isNetworkError(e) && !ErrorCodes.isShutdownError(e?.code)) {
            throw e;
        }
        jsTest.log.info("Skipping restore on unreachable or shutting-down node", {
            host,
            error: tojson(e),
        });
    } finally {
        node?.close();
    }
}

/**
 * Restores every node to its own captured settings.
 */
function restoreNodeSettings(db, priorSettingsPerNode, knobNames, failPointNames) {
    // fn() may have left a transaction pending on the caller's connection; commit it there before
    // touching per-node connections (see flushPendingTxnOnCallerConn).
    flushPendingTxnOnCallerConn(db);
    for (const nodeSettings of priorSettingsPerNode) {
        restoreSettingsOnNode(nodeSettings, knobNames, failPointNames);
    }
}

/*
 * Runs the given function with the query knobs and/or failpoints set, then sets the values
 * back to their original state before exiting.
 * It's important that each run of the property is independent from one another, so we'll always
 * reset the knobs to their original state even if the function throws an exception.
 *
 * The prior values are captured on, and restored to, each node individually. The node the caller
 * is connected to (e.g. a mongos in a sharded passthrough) can have different values than the
 * shards, so restoring every node from a single router-derived value would leak the wrong setting
 * onto the shards. Note that the knobs and failpoints are applied through runCommandOnAllShards,
 * which visits exactly the same nodes that are captured and restored here, so no node is left
 * with a modified value.
 */
export function runWithKnobs(db, fn, knobToVal = {}, failPointToMode = {}) {
    const adminDb = db.getSiblingDB("admin");
    const knobNames = Object.keys(knobToVal);
    const failPointNames = Object.keys(failPointToMode);
    // If there are no knobs or failpoints to change, return the result of the function since
    // there's no other work to do.
    if (knobNames.length === 0 && failPointNames.length === 0) {
        return fn();
    }

    // Capture the prior settings on every node that is about to be modified. Do this before
    // changing anything, so that the restore in the finally block is independent of the order in
    // which the knobs and failpoints were applied.
    const getParamObj = {getParameter: 1};
    for (const key of knobNames) {
        getParamObj[key] = 1;
    }
    for (const fpName of failPointNames) {
        getParamObj[`failpoint.${fpName}`] = 1;
    }

    // The capture below issues commands on direct per-node connections; make sure no
    // multi_stmt_txn override transaction is pending on the caller's connection first.
    flushPendingTxnOnCallerConn(db);

    const priorSettingsPerNode = FixtureHelpers.mapOnEachShardNode({
        db: adminDb,
        func: (nodeDb) => captureNodeSettings(nodeDb, getParamObj, knobNames, failPointNames),
    });

    try {
        if (knobNames.length > 0) {
            runSetParamCommand(adminDb, knobToVal);
        }
        for (const fpName of failPointNames) {
            runSetFailpointCommand(adminDb, fpName, failPointToMode[fpName]);
        }
        return fn();
    } finally {
        // Restore each node to its own original settings, even if fn() throws.
        restoreNodeSettings(db, priorSettingsPerNode, knobNames, failPointNames);
    }
}
