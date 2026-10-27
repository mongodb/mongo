// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/scripting/mozjs/shell/implscope.h"

#include "mongo/bson/oid.h"
#include "mongo/logv2/constants.h"
#include "mongo/scripting/mozjs/common/print_budget.h"
#include "mongo/scripting/mozjs/common/runtime.h"
#include "mongo/scripting/mozjs/common/types/oid.h"
#include "mongo/unittest/log_capture.h"
#include "mongo/unittest/unittest.h"

#include <algorithm>
#include <memory>

#include <boost/smart_ptr/shared_ptr.hpp>
#include <fmt/format.h>
#include <js/RootingAPI.h>
#include <js/TypeDecls.h>

namespace mongo {
namespace mozjs {
namespace {

class MozJSImplScopeTest : public unittest::Test {};

TEST_F(MozJSImplScopeTest, JsExceptionToStatusOutOfMemoryCheck) {
    mongo::ScriptEngine::setup(ExecutionEnvironment::TestRunner);
    {
        std::unique_ptr<mongo::Scope> scope(
            mongo::getGlobalScriptEngine()->newScopeForCurrentThread());
        auto* implscope = dynamic_cast<mongo::mozjs::MozJSImplScope*>(scope.get());
        ASSERT_TRUE(implscope != nullptr);
        JSAutoRealm ac(implscope->getJSContextForTest(), implscope->getGlobalForTest());
        JS_ReportOutOfMemory(implscope->getJSContextForTest());
        auto status = currentJSExceptionToStatus(implscope->getJSContextForTest(),
                                                 ErrorCodes::InternalError,
                                                 "Triggered exception from unit test.");
        ASSERT_EQ(status.code(), ErrorCodes::JSInterpreterFailure);
        ASSERT_STRING_CONTAINS(status.reason(), ErrorMessage::kOutOfMemory);
    }
    setGlobalScriptEngine(nullptr);
}

// OIDInfo::getOID returns a nil OID unless the object both stores an OID in its reserved slot
// AND has the class passed as checkClass. This test isolates the class check: it builds a fully
// constructed ObjectId (so its reserved slot is populated and the GetMaybePtrFromReservedSlot
// path can't be the reason for a nil result) and then calls getOID with a non-OID class. The
// only thing that can make getOID return OID() here is the checkClass mismatch.
TEST_F(MozJSImplScopeTest, GetOIDReturnsNilOIDOnClassMismatch) {
    mongo::ScriptEngine::setup(ExecutionEnvironment::TestRunner);
    {
        std::unique_ptr<mongo::Scope> scope(
            mongo::getGlobalScriptEngine()->newScopeForCurrentThread());
        auto* implscope = dynamic_cast<mongo::mozjs::MozJSImplScope*>(scope.get());
        ASSERT_TRUE(implscope != nullptr);

        auto* cx = implscope->getJSContextForTest();
        JSAutoRealm ac(cx, implscope->getGlobalForTest());

        auto* runtime = getCommonRuntime(cx);
        const JSClass* oidClass = runtime->oidProto().getJSClass();
        const JSClass* nonOidClass = runtime->numberLongProto().getJSClass();

        // Build a real ObjectId so its reserved slot holds a live OID pointer.
        const OID expected("507f1f77bcf86cd799439011");
        JS::RootedValue oidVal(cx);
        OIDInfo::make(cx, expected, &oidVal);
        JS::RootedObject oidObj(cx, oidVal.toObjectOrNull());

        // Positive control: with the matching class, the populated slot is returned. This proves
        // the reserved slot is non-null, ruling out the GetMaybePtrFromReservedSlot path below.
        ASSERT_EQ(OIDInfo::getOID(cx, oidObj, oidClass), expected);

        // Same populated object, but a mismatched checkClass. The slot is still non-null, so the
        // class check is the only thing that can produce a nil OID here.
        ASSERT_THROWS_CODE(
            OIDInfo::getOID(cx, oidObj, nonOidClass), DBException, ErrorCodes::BadValue);
    }
    setGlobalScriptEngine(nullptr);
}

// DBPointerInfo::construct defines the `ns` and `id` properties as JSPROP_READONLY, so a
// constructed DBPointer must be immutable from JavaScript. This test exercises the property
// through the public Scope interface: in sloppy mode the assignments are silently dropped and the
// original values must survive, while in strict mode the same assignments must throw a TypeError.
TEST_F(MozJSImplScopeTest, DBPointerPropertiesAreReadOnly) {
    mongo::ScriptEngine::setup(ExecutionEnvironment::TestRunner);
    {
        std::unique_ptr<mongo::Scope> scope(
            mongo::getGlobalScriptEngine()->newScopeForCurrentThread());

        // Sloppy mode: assignments to the read-only `ns` and `id` properties are ignored, so the
        // values observed afterwards must still match the ones passed to the constructor.
        scope->exec(
            "var dbp = DBPointer('originalNs', ObjectId('507f1f77bcf86cd799439011'));"
            "var originalId = dbp.id.toString();"
            "dbp.ns = 'mutatedNs';"
            "dbp.id = ObjectId('000000000000000000000000');"
            "var nsUnchanged = (dbp.ns === 'originalNs');"
            "var idUnchanged = (dbp.id.toString() === originalId);",
            "dbPointerReadOnlySloppy",
            false /* printResult */,
            true /* reportError */,
            true /* assertOnError */);

        ASSERT_TRUE(scope->getBoolean("nsUnchanged"));
        ASSERT_TRUE(scope->getBoolean("idUnchanged"));

        // Strict mode: assigning to a read-only property must throw a TypeError for both `ns` and
        // `id`.
        scope->exec(
            "var threwForNs = false;"
            "var threwForId = false;"
            "var dbp2 = DBPointer('originalNs', ObjectId('507f1f77bcf86cd799439011'));"
            "try { (function() { 'use strict'; dbp2.ns = 'mutatedNs'; })(); }"
            "catch (e) { threwForNs = (e instanceof TypeError); }"
            "try { (function() { 'use strict'; dbp2.id = ObjectId('000000000000000000000000'); "
            "})(); }"
            "catch (e) { threwForId = (e instanceof TypeError); }",
            "dbPointerReadOnlyStrict",
            false /* printResult */,
            true /* reportError */,
            true /* assertOnError */);

        ASSERT_TRUE(scope->getBoolean("threwForNs"));
        ASSERT_TRUE(scope->getBoolean("threwForId"));
    }
    setGlobalScriptEngine(nullptr);
}

TEST_F(MozJSImplScopeTest, DeleteGlobal_RemovesInstalledGlobal) {
    mongo::ScriptEngine::setup(ExecutionEnvironment::TestRunner);
    {
        std::unique_ptr<mongo::Scope> scope(
            mongo::getGlobalScriptEngine()->newScopeForCurrentThread());

        BSONObj doc = BSON("myFunc" << BSONCode("function() { return 1; }"));
        scope->setElement("myFunc", doc["myFunc"], doc);

        ScriptingFunction callFn = scope->createFunction("return myFunc();");
        ASSERT_EQ(0, scope->invoke(callFn, nullptr, nullptr, 0));
        ASSERT_EQ(1.0, scope->getNumber("__returnValue"));

        scope->deleteGlobal("myFunc");

        ScriptingFunction checkFn = scope->createFunction("return typeof myFunc === 'undefined';");
        ASSERT_EQ(0, scope->invoke(checkFn, nullptr, nullptr, 0));
        ASSERT_TRUE(scope->getBoolean("__returnValue"));
    }
    setGlobalScriptEngine(nullptr);
}

TEST_F(MozJSImplScopeTest, DeleteGlobal_NonExistentIsNoOp) {
    mongo::ScriptEngine::setup(ExecutionEnvironment::TestRunner);
    {
        std::unique_ptr<mongo::Scope> scope(
            mongo::getGlobalScriptEngine()->newScopeForCurrentThread());
        ASSERT_NO_THROW(scope->deleteGlobal("doesNotExist"));
    }
    setGlobalScriptEngine(nullptr);
}

void runPrint(Scope& scope, const std::string& code) {
    scope.exec(code,
               "printTest",
               false /* printResult */,
               true /* reportError */,
               true /* assertOnError */);
}

size_t longestLineContaining(const unittest::LogCaptureGuard& logs, const std::string& needle) {
    size_t longest = 0;
    for (auto&& line : logs.getText()) {
        if (line.find(needle) != std::string::npos) {
            longest = std::max(longest, line.size());
        }
    }
    return longest;
}

TEST_F(MozJSImplScopeTest, ServerPrintIsThrottledAfterBudgetAndResetRestoresIt) {
    mongo::ScriptEngine::setup(ExecutionEnvironment::Server);
    {
        std::unique_ptr<mongo::Scope> scope(
            mongo::getGlobalScriptEngine()->newScopeForCurrentThread());
        const auto kLine = std::string(1024, 'p');
        const auto kNumPrints = 2 * JSPrintBudget::kLimitBytes / kLine.size();

        unittest::LogCaptureGuard logs;
        runPrint(*scope,
                 fmt::format("for (let i = 0; i < {}; i++) print('{}');", kNumPrints, kLine));
        logs.stop();

        ASSERT_EQ(logs.countTextContaining(kLine), JSPrintBudget::kLimitBytes / kLine.size());
        ASSERT_EQ(logs.countBSONContainingSubset(BSON("id" << 13604400)), 1);

        scope->reset();
        logs.start();
        runPrint(*scope, "print('afterReset');");
        logs.stop();
        ASSERT_EQ(logs.countTextContaining("afterReset"), 1);
    }
    setGlobalScriptEngine(nullptr);
}

TEST_F(MozJSImplScopeTest, ServerPrintIsTruncated) {
    mongo::ScriptEngine::setup(ExecutionEnvironment::Server);
    {
        std::unique_ptr<mongo::Scope> scope(
            mongo::getGlobalScriptEngine()->newScopeForCurrentThread());
        constexpr size_t kPrintBytes =
            2 * logv2::constants::kDefaultMaxAttributeOutputSizeKB * 1024;

        unittest::LogCaptureGuard logs;
        runPrint(*scope, fmt::format("print('t'.repeat({}));", kPrintBytes));
        logs.stop();

        ASSERT_LTE(longestLineContaining(logs, "tttt"),
                   logv2::constants::kDefaultMaxAttributeOutputSizeKB * 1024);
    }
    setGlobalScriptEngine(nullptr);
}

TEST_F(MozJSImplScopeTest, ShellPrintIsNeitherThrottledNorTruncated) {
    mongo::ScriptEngine::setup(ExecutionEnvironment::TestRunner);
    {
        std::unique_ptr<mongo::Scope> scope(
            mongo::getGlobalScriptEngine()->newScopeForCurrentThread());
        constexpr size_t kPrintBytes = 2 * JSPrintBudget::kLimitBytes;

        unittest::LogCaptureGuard logs;
        runPrint(*scope, fmt::format("print('s'.repeat({})); print('stillPrinted');", kPrintBytes));
        logs.stop();

        ASSERT_EQ(longestLineContaining(logs, "ssss"), kPrintBytes);
        ASSERT_EQ(logs.countTextContaining("stillPrinted"), 1);
        ASSERT_EQ(logs.countBSONContainingSubset(BSON("id" << 13604400)), 0);
    }
    setGlobalScriptEngine(nullptr);
}

void runThrowWithStack(Scope& scope, size_t stackBytes) {
    scope.exec(
        fmt::format("var e = new Error('x'); e.stack = 'k'.repeat({}); throw e;", stackBytes),
        "errorTest",
        false /* printResult */,
        true /* reportError */,
        false /* assertOnError */);
}

TEST_F(MozJSImplScopeTest, ServerErrorStackIsTruncated) {
    mongo::ScriptEngine::setup(ExecutionEnvironment::Server);
    {
        std::unique_ptr<mongo::Scope> scope(
            mongo::getGlobalScriptEngine()->newScopeForCurrentThread());
        constexpr size_t kStackBytes =
            4 * logv2::constants::kDefaultMaxAttributeOutputSizeKB * 1024;

        unittest::LogCaptureGuard logs;
        runThrowWithStack(*scope, kStackBytes);
        logs.stop();

        const auto longest = longestLineContaining(logs, "kkkk");
        ASSERT_GT(longest, 0);
        ASSERT_LTE(longest, logv2::constants::kDefaultMaxAttributeOutputSizeKB * 1024);
    }
    setGlobalScriptEngine(nullptr);
}

TEST_F(MozJSImplScopeTest, ShellErrorStackIsNotTruncated) {
    mongo::ScriptEngine::setup(ExecutionEnvironment::TestRunner);
    {
        std::unique_ptr<mongo::Scope> scope(
            mongo::getGlobalScriptEngine()->newScopeForCurrentThread());
        constexpr size_t kStackBytes =
            4 * logv2::constants::kDefaultMaxAttributeOutputSizeKB * 1024;

        unittest::LogCaptureGuard logs;
        runThrowWithStack(*scope, kStackBytes);
        logs.stop();

        ASSERT_GT(longestLineContaining(logs, "kkkk"), kStackBytes);
    }
    setGlobalScriptEngine(nullptr);
}

}  // namespace

}  // namespace mozjs
}  // namespace mongo
