/**
 * Tests the server parameters that control OperationId lease sizing and reuse:
 * operationIdLeaseSize, allowReusingOperationIds, and operationIdReuseWaitPeriodSecs.
 */
function getParams(conn) {
    return assert.commandWorked(
        conn.adminCommand({
            getParameter: 1,
            operationIdLeaseSize: 1,
            allowReusingOperationIds: 1,
            operationIdReuseWaitPeriodSecs: 1,
        }),
    );
}

// Defaults.
{
    const conn = MongoRunner.runMongod();
    const params = getParams(conn);
    assert.eq(params.operationIdLeaseSize, 1024);
    assert.eq(params.allowReusingOperationIds, false);
    assert.eq(params.operationIdReuseWaitPeriodSecs, 3600);

    // operationIdLeaseSize is startup-only.
    assert.commandFailedWithCode(
        conn.adminCommand({setParameter: 1, operationIdLeaseSize: 2048}),
        ErrorCodes.IllegalOperation,
    );
    assert.eq(getParams(conn).operationIdLeaseSize, 1024);

    // allowReusingOperationIds can be toggled at runtime.
    assert.commandWorked(conn.adminCommand({setParameter: 1, allowReusingOperationIds: true}));
    assert.eq(getParams(conn).allowReusingOperationIds, true);
    assert.commandWorked(conn.adminCommand({setParameter: 1, allowReusingOperationIds: false}));
    assert.eq(getParams(conn).allowReusingOperationIds, false);

    // operationIdReuseWaitPeriodSecs can be raised at runtime but not set below one hour.
    assert.commandWorked(
        conn.adminCommand({setParameter: 1, operationIdReuseWaitPeriodSecs: 7200}),
    );
    assert.eq(getParams(conn).operationIdReuseWaitPeriodSecs, 7200);
    assert.commandWorked(
        conn.adminCommand({setParameter: 1, operationIdReuseWaitPeriodSecs: 3600}),
    );
    assert.commandFailedWithCode(
        conn.adminCommand({setParameter: 1, operationIdReuseWaitPeriodSecs: 3599}),
        ErrorCodes.BadValue,
    );
    assert.eq(getParams(conn).operationIdReuseWaitPeriodSecs, 3600);

    MongoRunner.stopMongod(conn);
}

// Every allowed lease size can be configured at startup.
for (const leaseSize of [1024, 2048, 4096]) {
    const conn = MongoRunner.runMongod({setParameter: {operationIdLeaseSize: leaseSize}});
    assert.neq(null, conn, `mongod failed to start with operationIdLeaseSize=${leaseSize}`);
    assert.eq(getParams(conn).operationIdLeaseSize, leaseSize);
    // The server is functional with the configured lease size.
    assert.commandWorked(conn.getDB("test").runCommand({ping: 1}));
    MongoRunner.stopMongod(conn);
}

// Invalid lease sizes are rejected at startup, including powers of two outside the allowed set.
for (const leaseSize of [0, 3000, 512, 8192]) {
    assert.throws(
        () => MongoRunner.runMongod({setParameter: {operationIdLeaseSize: leaseSize}}),
        [],
        `mongod unexpectedly started with operationIdLeaseSize=${leaseSize}`,
    );
}

// An invalid wait period is rejected at startup.
{
    assert.throws(
        () => MongoRunner.runMongod({setParameter: {operationIdReuseWaitPeriodSecs: 60}}),
        [],
        "mongod unexpectedly started with a too-small reuse wait period",
    );
}
