/**
 * Tests the --enableUnreleasedRolloutFlags startup option, which enables every Incremental Feature
 * Rollout (IFR) flag in the 'rollout' phase, and how it interacts with explicit
 * --setParameter values for an individual flag.
 *
 * Uses three test-only flags, one for each IFR phase:
 *   - featureFlagInDevelopmentForTest: 'in_development', off by default.
 *   - featureFlagRolloutForTest: 'rollout', off by default.
 *   - featureFlagReleaseForTest: 'release', on by default.
 *
 * @tags: [
 *   requires_fcv_91,
 * ]
 */
import {writeJSONConfigFile} from "jstests/libs/command_line/test_parsed_options.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";

const kFlags = [
    "featureFlagInDevelopmentForTest",
    "featureFlagRolloutForTest",
    "featureFlagReleaseForTest",
];

// Resmoke may inject values for these test flags through TestData.setParameters, which would mask
// the defaults this test is checking. Remove them for the duration of the test.
const originalTestData = TestData;
const strippedSetParameters = {...(TestData.setParameters || {})};
const strippedSetParametersMongos = {...(TestData.setParametersMongos || {})};
for (const flag of kFlags) {
    delete strippedSetParameters[flag];
    delete strippedSetParametersMongos[flag];
}
TestData = {
    ...TestData,
    setParameters: strippedSetParameters,
    setParametersMongos: strippedSetParametersMongos,
};

function getFlagValues(conn) {
    const res = assert.commandWorked(
        conn.adminCommand({getParameter: 1, ...Object.fromEntries(kFlags.map((f) => [f, 1]))}),
    );
    return Object.fromEntries(kFlags.map((f) => [f, res[f].value ?? res[f]]));
}

function assertFlagValues(conn, expected) {
    assert.eq(getFlagValues(conn), expected);
}

// Starts a mongod with the given options and asserts that the test feature flags have the
// expected values once it is up.
function assertMongodConfiguration(options, expected) {
    const conn = MongoRunner.runMongod(options);
    assert.neq(null, conn, "mongod failed to start with " + tojson(options));
    try {
        assertFlagValues(conn, expected);
    } finally {
        MongoRunner.stopMongod(conn);
    }
}

try {
    // Rollout flags are off by default, like in_development flags; only release flags are on.
    assertMongodConfiguration(
        {},
        {
            featureFlagInDevelopmentForTest: false,
            featureFlagRolloutForTest: false,
            featureFlagReleaseForTest: true,
        },
    );

    // The option turns on rollout flags but leaves in_development flags alone.
    assertMongodConfiguration(
        {enableUnreleasedRolloutFlags: ""},
        {
            featureFlagInDevelopmentForTest: false,
            featureFlagRolloutForTest: true,
            featureFlagReleaseForTest: true,
        },
    );

    // The option is a Bool with an implicit value of true, so an explicit value is accepted on
    // the command line as well: true enables rollout flags.
    assertMongodConfiguration(
        {enableUnreleasedRolloutFlags: true},
        {
            featureFlagInDevelopmentForTest: false,
            featureFlagRolloutForTest: true,
            featureFlagReleaseForTest: true,
        },
    );

    // ...and false leaves them off.
    assertMongodConfiguration(
        {enableUnreleasedRolloutFlags: false},
        {
            featureFlagInDevelopmentForTest: false,
            featureFlagRolloutForTest: false,
            featureFlagReleaseForTest: true,
        },
    );

    // A config file that explicitly sets the option to false leaves rollout flags off: the option
    // is a Bool, so an explicit false stays present in the parsed environment, and the server
    // must check the value and not just the option's presence.
    const disabledConfig = writeJSONConfigFile("rollout_flags_explicitly_disabled", {
        enableUnreleasedRolloutFlags: false,
    });
    assertMongodConfiguration(
        {config: disabledConfig},
        {
            featureFlagInDevelopmentForTest: false,
            featureFlagRolloutForTest: false,
            featureFlagReleaseForTest: true,
        },
    );

    // Precedence: an explicit setParameter wins over the option, with no startup error.
    // Explicitly disabling a rollout flag keeps it off even though the option would enable it.
    assertMongodConfiguration(
        {enableUnreleasedRolloutFlags: "", setParameter: {featureFlagRolloutForTest: false}},
        {
            featureFlagInDevelopmentForTest: false,
            featureFlagRolloutForTest: false,
            featureFlagReleaseForTest: true,
        },
    );

    // Explicitly enabling a rollout flag is consistent with the option.
    assertMongodConfiguration(
        {enableUnreleasedRolloutFlags: "", setParameter: {featureFlagRolloutForTest: true}},
        {
            featureFlagInDevelopmentForTest: false,
            featureFlagRolloutForTest: true,
            featureFlagReleaseForTest: true,
        },
    );

    // Explicitly enabling an in_development flag works alongside the option, which does not
    // otherwise affect that flag.
    assertMongodConfiguration(
        {enableUnreleasedRolloutFlags: "", setParameter: {featureFlagInDevelopmentForTest: true}},
        {
            featureFlagInDevelopmentForTest: true,
            featureFlagRolloutForTest: true,
            featureFlagReleaseForTest: true,
        },
    );

    // Explicitly disabling a release flag works alongside the option.
    assertMongodConfiguration(
        {enableUnreleasedRolloutFlags: "", setParameter: {featureFlagReleaseForTest: false}},
        {
            featureFlagInDevelopmentForTest: false,
            featureFlagRolloutForTest: true,
            featureFlagReleaseForTest: false,
        },
    );

    // Without the option, an explicit setParameter still enables an individual rollout flag.
    assertMongodConfiguration(
        {setParameter: {featureFlagRolloutForTest: true}},
        {
            featureFlagInDevelopmentForTest: false,
            featureFlagRolloutForTest: true,
            featureFlagReleaseForTest: true,
        },
    );

    // mongos accepts the option too, and the same precedence applies.
    const st = new ShardingTest({
        shards: 1,
        mongos: 1,
        rs: {nodes: 1},
        other: {
            mongosOptions: {
                enableUnreleasedRolloutFlags: "",
                setParameter: {
                    featureFlagInDevelopmentForTest: true,
                    featureFlagReleaseForTest: false,
                },
            },
            rsOptions: {enableUnreleasedRolloutFlags: ""},
        },
    });
    try {
        assertFlagValues(st.s, {
            featureFlagInDevelopmentForTest: true,
            featureFlagRolloutForTest: true,
            featureFlagReleaseForTest: false,
        });
        assertFlagValues(st.rs0.getPrimary(), {
            featureFlagInDevelopmentForTest: false,
            featureFlagRolloutForTest: true,
            featureFlagReleaseForTest: true,
        });
    } finally {
        st.stop();
    }
} finally {
    TestData = originalTestData;
}
