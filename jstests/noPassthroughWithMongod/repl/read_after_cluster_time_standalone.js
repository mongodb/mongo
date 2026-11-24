// Test that attempting to read after clusterTime fails if replication is not enabled.
// @tags: [
//   multiversion_incompatible,
//   assumes_standalone_mongod,
// ]

assert.commandFailedWithCode(
    db.runCommand({
        find: "user",
        filter: {x: 1},
        readConcern: {afterClusterTime: Timestamp(1, 1)},
    }),
    ErrorCodes.IllegalOperation,
);
