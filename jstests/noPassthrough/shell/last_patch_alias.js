/**
 * Tests last-patch selection and process arguments without starting an old binary.
 */
import {afterEach, beforeEach, describe, it} from "jstests/libs/mochalite.js";
import {ReplSetTest} from "jstests/libs/replsettest.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";

describe("last-patch binary selection", function () {
    let savedTestData;
    let savedSubstitutions;
    let savedStart;
    let savedOptions;

    beforeEach(function () {
        savedTestData = TestData;
        savedSubstitutions = MongoRunner.binVersionSubs;
        savedStart = globalThis._startMongoProgram;
        savedOptions = MongoRunner.savedOptions;
        MongoRunner.savedOptions = {};
        TestData = {
            ...savedTestData,
            enableTestCommands: true,
            setParameters: {},
            setParametersMongos: {},
        };
        MongoRunner.binVersionSubs = [...savedSubstitutions];
    });

    afterEach(function () {
        TestData = savedTestData;
        MongoRunner.binVersionSubs = savedSubstitutions;
        globalThis._startMongoProgram = savedStart;
        MongoRunner.savedOptions = savedOptions;
    });

    function selectBinary(fcv, binSuffix = fcv) {
        TestData.lastPatchBinary = {version: `${fcv}.1-rc7`, binSuffix, fcv};
    }

    function captureRawArguments(args) {
        let captured;
        globalThis._startMongoProgram = (...args) => {
            captured = args;
            return 12345;
        };
        MongoRunner._startWithArgs(args, undefined, false);
        return captured;
    }

    function captureArguments(binary, binVersion = "last-patch") {
        const options = MongoRunner.mongoOptions({
            binVersion,
            port: 12345,
            runId: "argument-test",
            noRemember: true,
        });
        return captureRawArguments(MongoRunner.arrOptions(binary, options));
    }

    function captureReplicaSetArguments(binVersion) {
        const rst = new ReplSetTest({
            name: "argument-test",
            nodes: 1,
            ports: [12345],
            useHostName: false,
        });
        let captured;
        rst._startMongod = (n, options) => {
            const normalized = MongoRunner.mongodOptions(options);
            captured = captureRawArguments(MongoRunner.arrOptions("mongod", normalized));
            rst.nodes[n] = {fullOptions: normalized};
        };
        rst.start(0, {
            binVersion,
            runId: "argument-test",
            noRemember: true,
            waitForConnect: false,
            setParameter: {
                featureFlagClusteredConfigTransactions: true,
                performTimeseriesCompressionIntermediateDataIntegrityCheckOnInsert: true,
                featureFlagMaxKeyDetection: true,
                "failpoint.hangBeforePersistingMaxKeyOrphanScanState": {mode: "off"},
                "failpoint.hangBeforePersistingMaxKeyZoneScanState": {mode: "off"},
            },
        });
        return captured;
    }

    function assertReplicaSetParameters(args, supports73, supports81, supports90) {
        for (const [parameter, expected] of [
            ["featureFlagClusteredConfigTransactions", supports73],
            ["performTimeseriesCompressionIntermediateDataIntegrityCheckOnInsert", supports81],
            ["featureFlagMaxKeyDetection", supports90],
            ["failpoint.hangBeforePersistingMaxKeyOrphanScanState", supports90],
            ["failpoint.hangBeforePersistingMaxKeyZoneScanState", supports90],
        ]) {
            assert.eq(
                expected,
                args.some((arg) => arg.startsWith(`${parameter}=`)),
                "Unexpected replica set startup parameter",
                {parameter, args},
            );
        }
    }

    const {latest, lastContinuous, lastLTS} = getFCVConstants();

    it("passes names with empty components through to the process launcher", function () {
        for (const programName of ["", "mongod-", "mongos-", "-9.0"]) {
            const args = captureRawArguments([programName, "--port", "12345"]);
            assert.eq(programName, args[0]);
        }
    });

    it("rejects a nonnumeric program version through version validation", function () {
        const error = assert.throws(() => captureRawArguments(["-mongod", "--port", "12345"]));
        assert(
            error.message.includes("MongoDB versions must have at least two components"),
            "Expected a version-validation error",
            {errorMessage: error.message},
        );
    });

    it("uses the selected suffix even when it equals the shell version", function () {
        selectBinary(latest, version());
        for (const binary of ["mongod", "mongos"]) {
            for (const binVersion of ["last-patch", " last-patch "]) {
                const args = captureArguments(binary, binVersion);
                assert.eq(`${binary}-${version()}`, args[0]);
                assert(!args.includes("--binSuffix"));
            }
            const currentPath =
                binary === "mongod" ? MongoRunner.getMongodPath() : MongoRunner.getMongosPath();
            assert.eq(currentPath, captureArguments(binary, "latest")[0]);
            assert.eq(currentPath, captureArguments(binary, "")[0]);
            const defaults = MongoRunner.mongoOptions({
                port: 12345,
                runId: "argument-test",
                noRemember: true,
            });
            assert.eq(currentPath, MongoRunner.arrOptions(binary, defaults)[0]);
        }
    });

    it("preserves the selected suffix when normalizing again and clears it for latest", function () {
        selectBinary(latest, version());
        const iterator = MongoRunner.versionIterator(["last-patch", "latest"]);
        const input = {
            binVersion: iterator,
            port: 12345,
            runId: "argument-test",
            noRemember: true,
        };
        const options = MongoRunner.mongoOptions(input);
        assert.eq("latest", iterator.current());
        const normalized = MongoRunner.mongoOptions(options);
        assert.eq(`mongod-${version()}`, MongoRunner.arrOptions("mongod", normalized)[0]);
        const switched = MongoRunner.mongoOptions({...normalized, binVersion: "latest"});
        assert.eq(MongoRunner.getMongodPath(), MongoRunner.arrOptions("mongod", switched)[0]);
        assert.eq("latest", iterator.current());
        const current = MongoRunner.mongoOptions(input);
        assert.eq(MongoRunner.getMongodPath(), MongoRunner.arrOptions("mongod", current)[0]);
        assert.eq("last-patch", iterator.current());
        const cycled = MongoRunner.mongoOptions(input);
        assert.eq(`mongod-${version()}`, MongoRunner.arrOptions("mongod", cycled)[0]);
    });

    for (const [binSuffix, comparisonVersion] of [
        ["9.0", "9.0"],
        ["9.0.1", "9.0.1"],
        ["9.0.1-rc7", "9.0.1-rc7"],
        ["dsc-old", "9.0"],
        ["9.0-dsc-old", "9.0"],
        ["latest", "9.0"],
        ["last-lts", "9.0"],
        ["last-continuous", "9.0"],
    ]) {
        it(`keeps executable identity and comparison detail for ${binSuffix}`, function () {
            selectBinary("9.0", binSuffix);
            assert.eq(binSuffix, MongoRunner.getBinVersionFor("last-patch"));
            assert.eq(
                comparisonVersion === "9.0" ? 0 : 1,
                MongoRunner.compareBinVersions("last-patch", "9.0.0"),
            );
            assert.eq(0, MongoRunner.compareBinVersions("last-patch", comparisonVersion));
            if (binSuffix === "9.0.1-rc7") {
                assert.throws(() => MongoRunner.compareBinVersions("last-patch", "9.0.1-rc8"));
            }

            for (const binary of ["mongod", "mongos"]) {
                let options = MongoRunner.mongoOptions({
                    binVersion: MongoRunner.versionIterator([" last-patch ", "latest"]),
                    port: 12345,
                    runId: "argument-test",
                });
                for (let i = 0; i < 3; ++i) {
                    assert.eq(comparisonVersion, options.binVersion);
                    assert.eq(binSuffix, options.binSuffix);
                    const args = captureRawArguments(MongoRunner.arrOptions(binary, options));
                    assert.eq(`${binary}-${binSuffix}`, args[0]);
                    assert(!args.includes("--binSuffix"));
                    options = MongoRunner.mongoOptions(options);
                }
                const restarted = MongoRunner.mongoOptions({
                    restart: {getDB() {}, runId: options.runId},
                });
                assert.eq(comparisonVersion, restarted.binVersion);
                assert.eq(binSuffix, restarted.binSuffix);
                assert.eq(`${binary}-${binSuffix}`, MongoRunner.arrOptions(binary, restarted)[0]);

                for (const alias of ["latest", "last-lts", "last-continuous"]) {
                    for (const request of [
                        alias,
                        ` ${alias} `,
                        MongoRunner.versionIterator([alias]),
                    ]) {
                        const switched = MongoRunner.mongoOptions({
                            ...options,
                            binVersion: request,
                        });
                        assert.eq(undefined, switched.binSuffix);
                        const expected =
                            alias === "latest"
                                ? binary === "mongod"
                                    ? MongoRunner.getMongodPath()
                                    : MongoRunner.getMongosPath()
                                : `${binary}-${MongoRunner.getBinVersionFor(alias)}`;
                        assert.eq(expected, MongoRunner.arrOptions(binary, switched)[0]);
                    }
                }
                const switched = MongoRunner.mongoOptions({...options, binVersion: "9.0.2"});
                assert.eq(undefined, switched.binSuffix);
                assert.eq(`${binary}-9.0.2`, MongoRunner.arrOptions(binary, switched)[0]);
            }
        });
    }

    it("preserves the selected suffix supplied by the mongos suite default", function () {
        selectBinary(latest, version());
        TestData.mongosBinVersion = "last-patch";
        const options = {
            configdb: "rs/localhost:12345",
            port: 12345,
            runId: "argument-test",
            noRemember: true,
        };
        const selected = MongoRunner.mongosOptions(options);
        assert.eq(`mongos-${version()}`, MongoRunner.arrOptions("mongos", selected)[0]);
        TestData.mongosBinVersion = "latest";
        const current = MongoRunner.mongosOptions(options);
        assert.eq(MongoRunner.getMongosPath(), MongoRunner.arrOptions("mongos", current)[0]);
    });

    it("advances the mongos suite-default iterator once per invocation", function () {
        selectBinary(latest, version());
        const iterator = MongoRunner.versionIterator(["last-patch", "latest"]);
        TestData.mongosBinVersion = iterator;
        const input = {
            configdb: "rs/localhost:12345",
            port: 12345,
            runId: "argument-test",
            noRemember: true,
        };
        const selected = MongoRunner.mongosOptions(input);
        assert.eq(`mongos-${version()}`, MongoRunner.arrOptions("mongos", selected)[0]);
        assert.eq("latest", iterator.current());
        const normalized = MongoRunner.mongosOptions(selected);
        assert.eq(`mongos-${version()}`, MongoRunner.arrOptions("mongos", normalized)[0]);
        assert.eq("latest", iterator.current());
        const current = MongoRunner.mongosOptions(input);
        assert.eq(MongoRunner.getMongosPath(), MongoRunner.arrOptions("mongos", current)[0]);
        assert.eq("last-patch", iterator.current());
    });

    it("distinguishes explicit last-patch and latest mongos requests in ShardingTest", function () {
        selectBinary(lastLTS, "latest");
        delete TestData.mongosBinVersion;
        const st = Object.assign(Object.create(ShardingTest.prototype), {
            _otherParams: {mongosOptions: {binVersion: "last-patch"}},
            _numConfigs: 1,
            _numShards: 1,
            _numMongos: 1,
        });
        assert.docEq(
            {isMixedVersion: true, oldestBinVersion: "last-lts"},
            st.getClusterVersionInfo(),
        );

        st._otherParams.mongosOptions.binVersion = "latest";
        assert.docEq(
            {isMixedVersion: false, oldestBinVersion: "latest"},
            st.getClusterVersionInfo(),
        );
    });

    for (const fcv of new Set([latest, lastContinuous, lastLTS])) {
        for (const binSuffix of [fcv, "dsc-old"]) {
            it(`resolves ${fcv} with suffix ${binSuffix}`, function () {
                selectBinary(fcv, binSuffix);
                assert.eq(binSuffix, MongoRunner.getBinVersionFor("last-patch"));
                assert.eq(fcv, binVersionToFCV("last-patch"));
                assert(MongoRunner.areBinVersionsTheSame("last-patch", fcv));

                const iterator = MongoRunner.versionIterator(["last-patch", "latest"]);
                assert.eq(binSuffix, MongoRunner.getBinVersionFor(iterator));

                for (const binary of ["mongod", "mongos"]) {
                    const args = captureArguments(binary);
                    assert.eq(`${binary}-${binSuffix}`, args[0]);
                    assert(args.includes("enableTestCommands=1"));
                    assert(!args.some((arg) => arg.includes(TestData.lastPatchBinary.version)));
                }
            });
        }
    }

    it("keeps a fixed old selection across latest-version changes", function () {
        selectBinary("42.2");
        for (const current of ["42.2.2", "42.3.0", "42.4.0"]) {
            MongoRunner.binVersionSubs[0] = new MongoRunner.VersionSub("latest", current);
            assert.eq(current, MongoRunner.getBinVersionFor("latest"));
            assert.eq("42.2", MongoRunner.getBinVersionFor("last-patch"));
            assert.eq("mongod-42.2", captureArguments("mongod")[0]);
        }
        selectBinary("42.3");
        assert.eq("42.3", MongoRunner.getBinVersionFor("last-patch"));
        assert.eq("mongod-42.3", captureArguments("mongod")[0]);
    });

    it("gates process parameters using the selected binary's FCV", function () {
        for (const fcv of ["8.3", "9.0"]) {
            selectBinary(fcv, "dsc-old");
            const args = captureArguments("mongod");
            assert.eq(
                fcv === "9.0",
                args.includes("featureFlagListIndexesAlwaysIncludesSimpleCollation=false"),
            );
            const normalized = MongoRunner.mongodOptions({
                binVersion: "last-patch",
                port: 12345,
                runId: "argument-test",
                noRemember: true,
                setParameter: {reshardingDocumentVerification: true},
            });
            assert.eq(fcv, normalized.binVersion);
            assert.eq("dsc-old", normalized.binSuffix);
            assert.eq(
                fcv === "9.0",
                normalized.setParameter.hasOwnProperty("reshardingDocumentVerification"),
            );
        }
    });

    for (const binSuffix of ["latest", "last-lts", "last-continuous"]) {
        it(`gates replica set parameters for selected suffix ${binSuffix}`, function () {
            for (const [fcv, supports73, supports81, supports90] of [
                ["7.2", false, false, false],
                ["8.0", true, false, false],
                ["8.3", true, true, false],
                ["9.0", true, true, true],
            ]) {
                selectBinary(fcv, binSuffix);
                const args = captureReplicaSetArguments("last-patch");
                assert.eq(`mongod-${binSuffix}`, args[0]);
                assertReplicaSetParameters(args, supports73, supports81, supports90);
            }
        });
    }

    it("preserves replica set parameter gates for numeric and latest requests", function () {
        selectBinary("8.3", "latest");
        for (const [binVersion, supports73, supports81, supports90] of [
            ["7.2", false, false, false],
            ["8.0", true, false, false],
            ["8.3", true, true, false],
            ["9.0.1-rc7", true, true, true],
            ["latest", true, true, true],
        ]) {
            const args = captureReplicaSetArguments(binVersion);
            assert.eq(
                binVersion === "latest" ? MongoRunner.getMongodPath() : `mongod-${binVersion}`,
                args[0],
            );
            assertReplicaSetParameters(args, supports73, supports81, supports90);
        }
    });

    it("rejects missing and invalid selection metadata only for last-patch", function () {
        const valid = {version: `${latest}.1`, binSuffix: latest, fcv: latest};
        const invalidSelections = [
            undefined,
            null,
            {},
            {error: "missing selected last-patch download"},
            {...valid, binSuffix: ""},
            {...valid, binSuffix: "../old"},
            {...valid, binSuffix: 42},
            {...valid, version: "invalid"},
            {...valid, fcv: "invalid"},
            {...valid, fcv: "42.0"},
            {...valid, binSuffix: "42.0"},
        ];
        for (const selection of invalidSelections) {
            TestData.lastPatchBinary = selection;
            assert.throws(() => MongoRunner.getBinVersionFor("last-patch"));
            assert.throws(() => captureArguments("mongod"));
            assert.throws(() => binVersionToFCV("last-patch"));
            for (const alias of ["latest", "last-continuous", "last-lts"]) {
                const expected = savedSubstitutions.find((sub) => sub.pattern === alias).version;
                assert.eq(expected, MongoRunner.getBinVersionFor(alias));
            }
            assert.eq("12.3", MongoRunner.getBinVersionFor("12.3"));
        }
    });
});
