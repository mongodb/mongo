import {DB} from "src/mongo/shell/db.js";
import {describe, it} from "jstests/libs/mochalite.js";

describe("DB.prototype.getServerBuildInfo sanitizer detection", function () {
    function getServerBuildInfoWithCcflags(ccflags) {
        const fakeDb = Object.create(DB.prototype);
        fakeDb._runCommandWithoutApiStrict = () => ({ok: 1, buildEnvironment: {ccflags}});
        return fakeDb.getServerBuildInfo();
    }

    it("detects no sanitizer in a plain build", function () {
        const buildInfo = getServerBuildInfoWithCcflags("-O2 -fno-omit-frame-pointer -g");
        assert(!buildInfo.isAddressSanitizerActive());
        assert(!buildInfo.isLeakSanitizerActive());
        assert(!buildInfo.isThreadSanitizerActive());
        assert(!buildInfo.isUndefinedBehaviorSanitizerActive());
    });

    it("detects a single sanitizer", function () {
        const buildInfo = getServerBuildInfoWithCcflags("-O2 -fsanitize=thread -g");
        assert(!buildInfo.isAddressSanitizerActive());
        assert(!buildInfo.isLeakSanitizerActive());
        assert(buildInfo.isThreadSanitizerActive());
        assert(!buildInfo.isUndefinedBehaviorSanitizerActive());
    });

    it("detects address and undefined sanitizers together (aubsan builds)", function () {
        let buildInfo = getServerBuildInfoWithCcflags(
            "-O2 -fsanitize=address -fsanitize-blacklist=/etc/asan_denylist.txt " +
                "-fsanitize=undefined -fsanitize-blacklist=/etc/ubsan_denylist.txt",
        );
        assert(buildInfo.isAddressSanitizerActive());
        assert(buildInfo.isUndefinedBehaviorSanitizerActive());
        assert(!buildInfo.isThreadSanitizerActive());

        buildInfo = getServerBuildInfoWithCcflags(
            "-O2 -fsanitize=undefined -fsanitize-blacklist=/etc/ubsan_denylist.txt" +
                "-fsanitize=address -fsanitize-blacklist=/etc/asan_denylist.txt ",
        );
        assert(buildInfo.isAddressSanitizerActive());
        assert(buildInfo.isUndefinedBehaviorSanitizerActive());
        assert(!buildInfo.isThreadSanitizerActive());
    });

    it("detects a sanitizer flag at the end of ccflags", function () {
        const buildInfo = getServerBuildInfoWithCcflags("-O2 -g -fsanitize=undefined");
        assert(buildInfo.isUndefinedBehaviorSanitizerActive());
        assert(!buildInfo.isAddressSanitizerActive());
    });

    it("detects comma-separated sanitizer lists", function () {
        let buildInfo = getServerBuildInfoWithCcflags("-O2 -fsanitize=address,undefined -g");
        assert(buildInfo.isAddressSanitizerActive());
        assert(buildInfo.isUndefinedBehaviorSanitizerActive());
        assert(!buildInfo.isThreadSanitizerActive());

        buildInfo = getServerBuildInfoWithCcflags("-O2 -fsanitize=undefined,address -g");
        assert(buildInfo.isAddressSanitizerActive());
        assert(buildInfo.isUndefinedBehaviorSanitizerActive());
        assert(!buildInfo.isThreadSanitizerActive());
    });
});
