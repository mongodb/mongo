// @tags: [requires_sharding]
import {describe, it} from "jstests/libs/mochalite.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";
import {
    getParameter,
    runWithParamsAllNonConfigNodes,
} from "jstests/noPassthrough/libs/server_parameter_helpers.js";

describe("runWithParamsAllNonConfigNodes", function () {
    it("restores the original query framework on each node", function () {
        const param = "internalQueryFrameworkControl";
        const routerMode = "trySbeRestricted";
        const shardMode = "trySbeEngine";
        const temporaryMode = "forceClassicEngine";
        const st = new ShardingTest({
            config: 1,
            mongos: 1,
            shards: 1,
            rs: {nodes: 1, setParameter: {[param]: shardMode}},
            mongosOptions: {setParameter: {[param]: routerMode}},
        });

        try {
            const nodes = [st.s, st.rs0.getPrimary()];
            const getModes = () => nodes.map((node) => getParameter(node, param));
            const originalModes = [routerMode, shardMode];

            assert.eq(originalModes, getModes(), "Unexpected initial framework modes");
            runWithParamsAllNonConfigNodes(st.s.getDB("admin"), {[param]: temporaryMode}, () => {
                assert.eq([temporaryMode, temporaryMode], getModes());
            });
            assert.eq(originalModes, getModes(), "Original framework modes were not restored");
        } finally {
            st.stop();
        }
    });
});
