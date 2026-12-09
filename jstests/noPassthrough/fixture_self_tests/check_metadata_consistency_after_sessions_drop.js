/** Verifies which metadata inconsistencies the sessions collection drop hook tolerates. */

import {describe, it} from "jstests/libs/mochalite.js";
import {MetadataConsistencyChecker} from "jstests/libs/server_catalog/check_metadata_consistency_helpers.js";

describe("metadata consistency checks around a sessions collection drop", function () {
    const sessionsUUIDMismatch = {
        type: "CollectionUUIDMismatch",
        details: {namespace: "config.system.sessions"},
        severity: "low",
    };
    const optionsWithUUIDMismatch = [
        {options: {uuid: UUID(), capped: false}, shards: ["shard0"]},
        {options: {uuid: UUID(), capped: false}, shards: ["shard1"]},
        {options: {uuid: UUID(), capped: false}, shards: ["shard2"]},
    ];
    const sessionsOptionsUUIDMismatch = {
        ...sessionsUUIDMismatch,
        type: "CollectionOptionsMismatch",
        details: {...sessionsUUIDMismatch.details, options: optionsWithUUIDMismatch},
    };
    function runCheck(inconsistencies, allowUUIDMismatch = false) {
        const mongos = {
            getDB: () => ({
                checkMetadataConsistency: () => ({toArray: () => [...inconsistencies]}),
            }),
            isGRPC: () => false,
        };
        const originalTestData = TestData;
        TestData = {
            ...TestData,
            backgroundSessionCollectionDrop: false,
            allowLowSeveritySessionsCollectionUUIDMismatch: allowUUIDMismatch,
        };
        try {
            MetadataConsistencyChecker.run(mongos);
        } finally {
            TestData = originalTestData;
        }
    }

    it("accepts both forms of a low-severity sessions UUID mismatch with the flag enabled", function () {
        runCheck([sessionsUUIDMismatch], true);
        runCheck([sessionsOptionsUUIDMismatch], true);
    });

    it("reports both forms of UUID mismatch when the flag is disabled", function () {
        for (const inconsistency of [sessionsUUIDMismatch, sessionsOptionsUUIDMismatch]) {
            const err = assert.throws(() => runCheck([inconsistency]));
            assert(err.message.includes("Found metadata inconsistencies"), {err});
        }
    });

    it("reports inconsistencies outside the UUID-only exception with the flag enabled", function () {
        const [first, second, third] = optionsWithUUIDMismatch;
        const failures = [
            {
                ...sessionsOptionsUUIDMismatch,
                details: {
                    ...sessionsOptionsUUIDMismatch.details,
                    options: [
                        {options: {capped: true}, shards: ["shard0"]},
                        {options: {capped: false, unsplittable: false}, shards: ["config"]},
                    ],
                },
            },
            {
                ...sessionsOptionsUUIDMismatch,
                details: {
                    ...sessionsOptionsUUIDMismatch.details,
                    options: [
                        first,
                        second,
                        {...third, options: {...third.options, collation: {locale: "en"}}},
                    ],
                },
            },
            {...sessionsUUIDMismatch, severity: "high"},
            {...sessionsUUIDMismatch, details: {namespace: "test.coll"}},
            {...sessionsUUIDMismatch, type: "MissingLocalCollection"},
            {...sessionsOptionsUUIDMismatch, severity: "high"},
            {
                ...sessionsOptionsUUIDMismatch,
                details: {...sessionsOptionsUUIDMismatch.details, namespace: "test.coll"},
            },
        ];
        for (const inconsistency of failures) {
            const err = assert.throws(() => runCheck([inconsistency], true));
            assert(err.message.includes("Found metadata inconsistencies"), {err, inconsistency});
        }
    });
});
