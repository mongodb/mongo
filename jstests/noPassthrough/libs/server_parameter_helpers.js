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
        "Cannot safely execute setParameterOnAllNonConfigNodes in a test suite where the cluster topology is unstable (e.g., shards are being added or removed). Please add the assumes_stable_shard_list tag to the test to exclude it from this specific suite.",
    );
    const hostList = DiscoverTopology.findNonConfigNodes(conn);
    for (let host of hostList) {
        const hostConn = new Mongo(host);
        assert.commandWorked(setParameter(hostConn, field, value));
    }
}

export function setParametersOnAllNonConfigNodes(conn, paramsToSet, beforeSet) {
    assert(
        !(TestData.addRemoveShard || TestData.hasRandomShardsAddedRemoved),
        "Cannot safely execute setParametersOnAllNonConfigNodes in a test suite where the cluster topology is unstable (e.g., shards are being added or removed). Please add the assumes_stable_shard_list tag to the test to exclude it from this specific suite.",
    );
    const hostList = DiscoverTopology.findNonConfigNodes(conn);
    for (let host of hostList) {
        const hostConn = new Mongo(host);
        beforeSet?.(hostConn);
        assert.commandWorked(setParameters(hostConn, paramsToSet));
    }
}

export function runWithParamsAllNonConfigNodes(db, paramsToSet, fn) {
    const fields = Object.keys(paramsToSet);
    assert(!fields.includes("setParameter"), "paramsToSet must not include setParameter");
    const prevVals = new Map();
    try {
        setParametersOnAllNonConfigNodes(db.getMongo(), paramsToSet, (node) => {
            prevVals.set(node, {});
            const entries = Object.entries(getParameters(node, fields));
            const params = Object.fromEntries(entries.filter(([, value]) => value !== undefined));
            prevVals.set(node, params);
        });
        return fn();
    } finally {
        try {
            for (const [node, params] of [...prevVals].reverse()) {
                if (Object.keys(params).length > 0) {
                    assert.commandWorked(setParameters(node, params));
                }
            }
        } finally {
            prevVals.forEach((_, node) => node.close());
        }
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
