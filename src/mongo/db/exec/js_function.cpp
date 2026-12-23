// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/exec/js_function.h"

#include "mongo/bson/util/builder.h"
#include "mongo/bson/util/builder_fwd.h"
#include "mongo/db/auth/authorization_session.h"
#include "mongo/db/auth/user_name.h"
#include "mongo/db/client.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/query/query_execution_knobs_gen.h"
#include "mongo/db/query/query_integration_knobs_gen.h"
#include "mongo/db/query/query_optimization_knobs_gen.h"
#include "mongo/db/tenant_id.h"
#include "mongo/platform/atomic.h"
#include "mongo/scripting/engine.h"
#include "mongo/util/assert_util.h"

#include <utility>


namespace mongo {

JsFunction::JsFunction(OperationContext* opCtx, std::string code, const DatabaseName& dbName) {
    _init(opCtx, std::move(code), dbName);
}

JsFunction::JsFunction(const JsFunction& other) {
    _init(Client::getCurrent()->getOperationContext(), other._code, other._dbName);
}

JsFunction& JsFunction::operator=(const JsFunction& other) {
    if (this != &other) {
        _init(Client::getCurrent()->getOperationContext(), other._code, other._dbName);
    }
    return *this;
}

void JsFunction::_init(OperationContext* opCtx, std::string code, const DatabaseName& dbName) {
    invariant(opCtx != nullptr);
    uassert(6108304, "no globalScriptEngine in $where parsing", getGlobalScriptEngine());
    uassert(6108305, "ns for $where cannot be empty", !dbName.isEmpty());

    _code = std::move(code);
    _dbName = dbName;

    // Every JsFunction gets a new scope of its own, which no other $where (or user) ever uses.
    opCtx->checkForInterrupt();
    _scope.reset(getGlobalScriptEngine()->newScope());
    _scope->registerOperation(opCtx);
    const ScopeGuard guard([&] { _scope->unregisterOperation(); });
    _scope->setLocalDB(_dbName);
    _scope->loadStored(opCtx, true);

    _func = _scope->createFunction(_code.c_str());
    uassert(6108306, "$where compile error", _func);
}

bool JsFunction::runAsPredicate(const BSONObj& obj) const {
    auto* opCtx = Client::getCurrent()->getOperationContext();
    _scope->registerOperation(opCtx);
    const ScopeGuard scopeOpCtxGuard([&] { _scope->unregisterOperation(); });

    _scope->advanceGeneration();
    try {
        return _scope->execPredicate(_func, obj, internalQueryJavaScriptFnTimeoutMillis.load());
    } catch (const DBException& ex) {
        if (ErrorCodes::isInterruption(ex.code())) {
            opCtx->resetInterruptCheckWindow();
        }
        throw;
    }
}

size_t JsFunction::getApproximateSize() const {
    // The memory pointed to by _scope is owned by the MozJS engine, so we do not account
    // for the size of that memory here.
    return sizeof(JsFunction);
}
}  // namespace mongo
