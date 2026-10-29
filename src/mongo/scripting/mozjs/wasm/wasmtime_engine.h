// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/base/error_codes.h"
#include "mongo/scripting/engine.h"
#include "mongo/scripting/mozjs/wasm/bridge/bridge.h"
#include "mongo/util/time_support.h"

#include <chrono>
#include <functional>
#include <mutex>
#include <vector>

namespace mongo {
namespace mozjs {

class WasmtimeImplScope;

/**
 * Derives the kill reason a JS scope should be killed with for 'opCtx', or ErrorCodes::OK if the
 * operation is not interrupted. Mirrors OperationContext::checkForInterruptNoAssert() priority:
 *   1. an expired deadline (honoring the maxTimeNeverTimeOut/maxTimeAlwaysTimeOut failpoints)
 *      outranks everything, e.g. MaxTimeMSExpired;
 *   2. then the recorded kill status (killOp, killCursors, shutdown, ...);
 *   3. then a disconnected client session (SERVER-130767: an op stuck inside JS never polls
 *      checkForInterrupt(), so nothing else ever discovers the disconnect).
 *
 * Concurrency: per getKillStatus()'s contract, the caller must either be the thread executing
 * on behalf of 'opCtx' or hold the lock on the Client owning it. The kill-op listener paths
 * (interrupt()/interruptAll()) are called with that lock held; WasmtimeImplScope's
 * kill()/isKillPending() take it before calling this from the DeadlineMonitor thread.
 */
ErrorCodes::Error scriptKillReasonFor(OperationContext* opCtx);

/**
 * Host-side JavaScript engine that runs on mongod. Implements the ScriptEngine interface by
 * loading the MozJS JavaScript runtime as a pre-compiled AOT WASM module (mozjs_wasm_api.cwasm)
 * and executing JavaScript inside the Wasmtime sandbox. Each Scope, WasmtimeImplScope, communicates
 * with the in-WASM MozJSScriptEngine (see wasm/engine/engine.h) via the C ABI bridge in
 * MozJSWasmBridge (see wasm/bridge/bridge.h).
 *
 * This class runs entirely outside the WASM module. For the counterpart that runs inside the WASM
 * module, see wasm/engine/engine.h.
 */
class WasmtimeScriptEngine final : public mongo::ScriptEngine {
public:
    WasmtimeScriptEngine();
    ~WasmtimeScriptEngine() override;

    void runTest() override {}

    bool utf8Ok() const override {
        return true;
    }

    mongo::Scope* createScope() override;
    mongo::Scope* createScopeForCurrentThread(boost::optional<int> jsHeapLimitMB) override;

    void interrupt(ClientLock&, OperationContext*) override;

    void interruptAll(ServiceContextLock&) override;

    void enableJavaScriptProtection(bool value) override;
    bool isJavaScriptProtectionEnabled() const override;

    int getJSHeapLimitMB() const override;
    void setJSHeapLimitMB(int limit) override;

    bool getJSUseLegacyMemoryTracking() const override;
    void setJSUseLegacyMemoryTracking(bool shouldUseLegacy) override;

    // These are mongosh-specific and not needed as part of runtime, so we can just make them
    // unreachable for now.
    std::string getLoadPath() const override { MONGO_UNREACHABLE };
    void setLoadPath(const std::string& loadPath) override { MONGO_UNREACHABLE };
    std::string getInterpreterVersionString() const override { MONGO_UNREACHABLE };

    // Allow impl scopes to register with their OperationContext so interrupts can find them.
    void registerOperation(OperationContext* ctx,
                           WasmtimeImplScope* scope,
                           std::function<void()> onTeardown);
    // Removes 'scope's entry from the registrations on 'opCtx'. Other scopes' overlapping
    // registrations are left intact: a stale unregister must never remove another registrant.
    void unregisterOperation(OperationContext* opCtx, WasmtimeImplScope* scope);

    // Creates the bridges of this engine's scopes from a shared WasmEngineContext. 'data' must
    // outlive the factory.
    class BridgeFactory {
    public:
        BridgeFactory(const uint8_t* data, size_t size);

        std::unique_ptr<wasm::MozJSWasmBridge> create(wasm::MozJSWasmBridge::Options opts);

    private:
        const std::shared_ptr<wasm::WasmEngineContext> _context;
    };

private:
    // Creates the bridges of every scope on this engine from one long-lived WasmEngineContext
    // (Engine + deserialized Component + Linker), created on the first scope. A WasmEngineContext
    // is structurally immutable after construction; the engine's interrupt-epoch counter is shared
    // mutable state, but it is isolated per Store by each bridge's epoch-deadline callback (see
    // bridge.cpp). The context is explicitly designed to back many bridges: MozJSWasmBridge
    // instantiates a fresh per-Store Instance from the shared _component/_linker. Deserializing the
    // component once — instead of per scope — eliminates the dominant cold-start cost (~90% of a
    // cold scope creation; the rest is per-Store instantiation + SpiderMonkey init). It also
    // sidesteps the Wasmtime ASAN double-free from concurrent wasmtime_component_deserialize of the
    // same bytes, and the cross-thread destruction hazard, because the context is deserialized
    // exactly once and destroyed exactly once at engine teardown. Per-scope WASM linear-memory
    // reservation is unaffected (it belongs to each Store, not the shared context).
    std::once_flag _bridgeFactoryOnce;
    std::shared_ptr<BridgeFactory> _bridgeFactory;
};

}  // namespace mozjs
}  // namespace mongo
