// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/config.h"
#include "mongo/scripting/config_engine_gen.h"
#include "mongo/scripting/config_engine_wasm_gen.h"
#include "mongo/scripting/mozjs/wasm/bridge/bridge.h"
#include "mongo/scripting/mozjs/wasm/bridge/wasm_helpers.h"
#include "mongo/scripting/mozjs/wasm/embedded_wasm_resource.h"
#include "mongo/scripting/mozjs/wasm/wasmtime_engine.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/scopeguard.h"

namespace mongo::mozjs {
namespace {

using wasm::MozJSWasmBridge;
using wasm::wasm_helpers::convertBsonToWcVal;

// Invokes 'source' with 'args' on 'bridge' and returns the function's result.
BSONObj invoke(MozJSWasmBridge& bridge, std::string_view source, const BSONObj& args = {}) {
    const auto fn = bridge.createFunction(source);
    auto result = bridge.invokeFunction(fn, convertBsonToWcVal(args));
    uassertStatusOK(result.getStatus());
    return result.getValue()["__returnValue"].wrap("");
}

// ---------------------------------------------------------------------------
// Bridges created from the pre-initialized snapshot
// ---------------------------------------------------------------------------

class WasmBridgeSnapshotTest : public unittest::Test {
protected:
    // Creates a bridge as WasmtimeImplScope does.
    std::unique_ptr<MozJSWasmBridge> create(uint32_t jsHeapLimitMB = 0) {
        MozJSWasmBridge::Options opts{};
        opts.jsHeapLimitMB = jsHeapLimitMB;
        opts.linearMemoryLimitMB = gWasmtimeStoreMemoryLimitMB.load();
        opts.javascriptProtection = gJavascriptProtection.load();
        auto bridge = _bridgeFactory.create(opts);
        invariant(bridge->initialize());
        return bridge;
    }

private:
    WasmtimeScriptEngine::BridgeFactory _bridgeFactory{wasm::getEmbeddedWasmResource().first,
                                                       wasm::getEmbeddedWasmResource().second};
};

TEST_F(WasmBridgeSnapshotTest, CreateReturnsNewInitializedBridges) {
    auto first = create();
    auto second = create();
    ASSERT_TRUE(first->isInitialized());
    ASSERT_TRUE(second->isInitialized());
    ASSERT_NE(first.get(), second.get());
}

// Each bridge starts from the snapshot, so nothing one bridge does is visible to another.
TEST_F(WasmBridgeSnapshotTest, BridgesShareNoJsState) {
    auto first = create();
    invoke(*first, "function() { globalThis.secret = 'alice'; Object.prototype.leak = 1; }");

    auto second = create();
    ASSERT_EQ(
        "undefined|undefined",
        invoke(*second, "function() { return typeof globalThis.secret + '|' + typeof ({}).leak; }")
            .firstElement()
            .str());
}

// The snapshot is taken once at build time; per-bridge random state must still differ.
TEST_F(WasmBridgeSnapshotTest, BridgesDoNotShareRandomState) {
    auto sample = [&] {
        auto bridge = create();
        return invoke(*bridge,
                      "function() { return [Math.random(), Math.random(), Math.random()].join(); }")
            .firstElement()
            .str();
    };
    ASSERT_NE(sample(), sample());
}

#if defined(MONGO_CONFIG_DEBUG_BUILD)
// SpiderMonkey seeds its hash-key generators (behind Map/Set hashing and symbol hash codes) during
// startup, i.e. before the snapshot; each bridge must still get its own keys. JS cannot observe
// them, so this uses a debug-build-only helper.
TEST_F(WasmBridgeSnapshotTest, BridgesDoNotShareRandomHashKeys) {
    auto fingerprint = [&] {
        auto bridge = create();
        return invoke(*bridge, "function() { return __hashKeyFingerprintForTest(); }")
            .firstElement()
            .str();
    };
    ASSERT_NE(fingerprint(), fingerprint());
}
#endif

// The snapshot starts the engine with the default heap limit; a bridge's own limit must still
// apply.
TEST_F(WasmBridgeSnapshotTest, HeapLimitAppliesToRestoredEngine) {
    // About 64 MB of GC-managed objects (string characters are not counted against the heap).
    constexpr auto kAllocate64MB =
        "function() { var a = []; for (var i = 0; i < 1000000; i++) a.push({x: i, y: i}); "
        "return a.length; }";

    auto defaultLimit = create();
    ASSERT_EQ(1000000, invoke(*defaultLimit, kAllocate64MB).firstElement().numberInt());

    auto smallLimit = create(16);
    ASSERT_THROWS(invoke(*smallLimit, kAllocate64MB), DBException);
}

// The snapshot starts the engine with javascriptProtection off; a bridge created while it is on
// must not evaluate BSON Code values.
TEST_F(WasmBridgeSnapshotTest, JavascriptProtectionAppliesToRestoredEngine) {
    const bool original = gJavascriptProtection.load();
    ON_BLOCK_EXIT([&] { gJavascriptProtection.store(original); });
    auto codeType = [&] {
        auto bridge = create();
        return invoke(*bridge,
                      "function(doc) { return typeof doc.code; }",
                      BSON("doc" << BSON("code" << BSONCode("function() { return 1; }"))))
            .firstElement()
            .str();
    };

    gJavascriptProtection.store(false);
    ASSERT_EQ("function", codeType());
    gJavascriptProtection.store(true);
    ASSERT_NE("function", codeType());
}

}  // namespace
}  // namespace mongo::mozjs
