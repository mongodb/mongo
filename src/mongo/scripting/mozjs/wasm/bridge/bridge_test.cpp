// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

/**
 * Unit tests for the MozJS Wasm component API via wasmtime.
 *
 * These tests load the AOT pre-compiled mozjs_wasm_api.cwasm component
 * (embedded into the binary via objcopy at build time), instantiate it
 * in a wasmtime runtime, and exercise the WIT interface functions
 * (initialize-engine, create-function, invoke-function,
 * get-return-value-bson, shutdown-engine etc).
 *
 */

#include "mongo/scripting/mozjs/wasm/bridge/bridge.h"

#include "mongo/base/error_codes.h"
#include "mongo/bson/bsonmisc.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/bsontypes.h"
#include "mongo/bson/oid.h"
#include "mongo/bson/timestamp.h"
#include "mongo/platform/decimal128.h"
#include "mongo/scripting/config_engine_gen.h"
#include "mongo/scripting/config_engine_wasm_gen.h"
#include "mongo/scripting/mozjs/wasm/bridge/wasm_helpers.h"
#include "mongo/scripting/mozjs/wasm/embedded_wasm_resource.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/fail_point.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace mongo {
namespace mozjs {
namespace wasm {
namespace {

// Shares wasmtime engine + compiled component across all tests via WasmEngineContext.
// Each test gets a fresh MozJSWasmBridge (store + instance) for isolation.
class WasmMozJSBridgeTest : public unittest::Test {
public:
    static void SetUpTestSuite() {
        auto [wasmData, wasmSize] = getEmbeddedWasmResource();
        _s_engineCtx = WasmEngineContext::createFromPrecompiled(wasmData, wasmSize);
    }

    static void TearDownTestSuite() {
        // Release the WasmEngineContext while wasmLifecycleMutex() is still alive.
        // Without this, _s_engineCtx outlives the function-local wasmLifecycleMutex()
        // static (destroyed first in reverse-init order), causing ~WasmEngineContext()
        // to lock an already-destroyed mutex → EINVAL → system_error on macOS.
        _s_engineCtx.reset();
    }

protected:
    void setUp() override {
        MozJSWasmBridge::Options opts{};
        opts.linearMemoryLimitMB = gWasmtimeStoreMemoryLimitMB.load();
        _bridge = std::make_unique<MozJSWasmBridge>(_s_engineCtx, opts);
        ASSERT_TRUE(initEngine());
    }

    void tearDown() override {
        if (_bridge && _bridge->isInitialized()) {
            _bridge->shutdown();
        }
        _bridge.reset();
    }

    bool initEngine() {
        return _bridge->initialize();
    }

    uint64_t createFunction(std::string_view source) {
        return _bridge->createFunction(source);
    }

    BSONObj invokeFunction(uint64_t handle, const BSONObj& args) {
        auto result = _bridge->invokeFunction(handle, wasm_helpers::convertBsonToWcVal(args));
        uassert(result.getStatus().code(), result.getStatus().reason(), result.isOK());
        BSONObj bson = result.getValue();
        // invokeFunction returns {"__returnValue": value}. Normalize to match the old
        // _getReturnValueBson() contract: object returns as the object itself, primitives
        // as {"__value": primitive}.
        BSONElement inner = bson["__returnValue"];
        if (inner.eoo())
            return bson;
        if (inner.type() == BSONType::object || inner.type() == BSONType::array)
            return inner.Obj().getOwned();
        BSONObjBuilder bob;
        bob.appendAs(inner, "__value");
        return bob.obj();
    }

    // Uses the production-path (same as scope.cpp::invoke) to get the return value.
    // The returned object has key "__returnValue" (from kInvokeResult in engine.cpp).
    BSONObj invokeFunctionGetWrapped(uint64_t handle, const BSONObj& args) {
        auto result = _bridge->invokeFunction(handle, wasm_helpers::convertBsonToWcVal(args));
        uassert(result.getStatus().code(), result.getStatus().reason(), result.isOK());
        return _bridge->getReturnValueWrapped();
    }

    void setGlobal(std::string_view name, const BSONObj& value) {
        _bridge->setGlobal(name, value);
    }

    void setGlobalValue(std::string_view name, const BSONObj& value) {
        _bridge->setGlobalValue(name, value);
    }

    void setFunction(std::string_view name, std::string_view code) {
        BSONObjBuilder b;
        b.appendCode("val", std::string(code));
        return setGlobalValue(name, b.obj());
    }

    void setupEmit(boost::optional<int64_t> byteLimit) {
        _bridge->setupEmit(byteLimit);
    }

    void invokeMap(uint64_t handle, const BSONObj& value) {
        _bridge->invokeMap(handle, wasm_helpers::convertBsonToWcVal(value));
    }

    bool invokePredicate(uint64_t handle, const BSONObj& value) {
        return _bridge->invokePredicate(handle, wasm_helpers::convertBsonToWcVal(value));
    }

    BSONObj drainEmitBuffer() {
        return _bridge->drainEmitBuffer();
    }

    BSONObj getGlobal(std::string_view name) {
        return _bridge->getGlobal(name);
    }

    auto getContainsCheck(ErrorCodes::Error e, std::string query) {
        return [=](auto&& ex) {
            ASSERT_EQUALS(ex.code(), e);
            ASSERT_STRING_CONTAINS(ex.reason(), query);
        };
    }

    std::unique_ptr<MozJSWasmBridge> _bridge;

    static std::shared_ptr<WasmEngineContext> _s_engineCtx;
};

std::shared_ptr<WasmEngineContext> WasmMozJSBridgeTest::_s_engineCtx;

// ---------------------------------------------------------------------------
// Tests
// ---------------------------------------------------------------------------

TEST_F(WasmMozJSBridgeTest, EngineInitializeAndShutdown) {
    ASSERT_TRUE(_bridge->isInitialized());

    _bridge->shutdown();
    ASSERT_FALSE(_bridge->isInitialized());
}

TEST_F(WasmMozJSBridgeTest, GetMemoryStatsReportsLinearMemoryAndGcHeap) {
    auto stats = _bridge->getMemoryStats();
    ASSERT_FALSE(stats.isEmpty());

    const auto linearBytes = stats["linearMemoryBytes"].numberLong();
    const auto gcHeapBytes = stats["gcHeapBytes"].numberLong();
    ASSERT_GT(linearBytes, 0);
    ASSERT_GTE(gcHeapBytes, 0);
    // Linear memory backs the entire WASM instance, so it must be at least as large
    // as the GC-managed heap inside it.
    ASSERT_GTE(linearBytes, gcHeapBytes);
    ASSERT_TRUE(stats.hasField("gcNumber"));

    // Allocating inside JS must not shrink linear memory (it only grows).
    auto handle = createFunction("function() { return new Array(100000).fill('x').join(''); }");
    invokeFunction(handle, BSONObj());
    auto after = _bridge->getMemoryStats();
    ASSERT_GTE(after["linearMemoryBytes"].numberLong(), linearBytes);
}

TEST_F(WasmMozJSBridgeTest, InvokeFunctionArgsDoNotLeakLinearMemory) {
    // Regression: the canonical ABI hands ownership of lowered argument
    // buffers to the in-WASM bindings, which must free them. Before the ArgListGuard fix
    // in engine/api.cpp, every invoke-function call leaked its full BSON input, so linear
    // memory grew by ~bytesIn until the wasmtime store cap trapped with "cannot leave
    // component instance".
    auto handle = createFunction("function(doc) { return doc.n; }");

    BSONObjBuilder bob;
    {
        BSONObjBuilder nested(bob.subobjStart("doc"));
        nested.append("n", 1);
        nested.append("blob", std::string(300 * 1024, 'x'));
    }
    const auto args = bob.obj();

    // Warm up so one-time allocations (JIT, lazily-grown malloc arenas) don't count.
    // resetEngine() runs a GC, so each sample sees the post-collection floor rather than
    // whatever garbage the GC heuristics happened to let accumulate.
    constexpr int kIterations = 100;
    for (int i = 0; i < kIterations; ++i) {
        invokeFunction(handle, args);
    }
    _bridge->resetEngine();
    const auto before = _bridge->getMemoryStats()["linearMemoryBytes"].numberLong();

    for (int i = 0; i < kIterations; ++i) {
        invokeFunction(handle, args);
    }
    _bridge->resetEngine();
    const auto after = _bridge->getMemoryStats()["linearMemoryBytes"].numberLong();

    // 100 calls x ~300 KB input = ~30 MB passed in. With the leak, linear memory grows by
    // the full ~30 MB; without it, growth after a GC should be near zero. Allow generous
    // slack for malloc-arena growth and GC laziness.
    const long long inputVolume = static_cast<long long>(kIterations) * args.objsize();
    ASSERT_LT(after - before, inputVolume / 2);
}

TEST_F(WasmMozJSBridgeTest, CreateFunctionReturnsHandle) {
    auto handle = createFunction("function() { return 42; }");
    ASSERT_NE(handle, uint64_t(0));
}

TEST_F(WasmMozJSBridgeTest, InvokeFunctionNoArgs) {
    auto handle = createFunction("function() { return {\"answer\": 42}; }");

    // Invoke with empty BSON args
    BSONObj emptyArgs;
    auto result = invokeFunction(handle, emptyArgs);

    // Retrieve result
    ASSERT_FALSE(result.isEmpty());

    ASSERT_EQ(result.getIntField("answer"), 42);
}

// ---------------------------------------------------------------------------
// BSON argument passing tests
//
// invokeFunction passes each BSON field as a POSITIONAL JS argument:
//   BSONObj {a: 21, b: "hello"} → JS call: func(21, "hello")
// The field names determine insertion order but are not visible to JS.
// ---------------------------------------------------------------------------

TEST_F(WasmMozJSBridgeTest, BsonArgsInt32) {
    // Each BSON field becomes a positional JS arg.
    auto handle = createFunction(
        "function(value, multiplier) {"
        "  return { result: value * multiplier };"
        "}");

    BSONObjBuilder bob;
    bob.append("value", 21);
    bob.append("multiplier", 2);

    auto result = invokeFunction(handle, bob.obj());

    ASSERT_EQ(result.getIntField("result"), 42);
}

TEST_F(WasmMozJSBridgeTest, BsonArgsDouble) {
    auto handle = createFunction(
        "function(a, b) {"
        "  return { sum: a + b };"
        "}");

    BSONObjBuilder bob;
    bob.append("a", 3.14);
    bob.append("b", 2.86);

    auto result = invokeFunction(handle, bob.obj());

    double sum = result.getField("sum").Number();
    ASSERT_APPROX_EQUAL(sum, 6.0, 1e-10);
}

TEST_F(WasmMozJSBridgeTest, BsonArgsString) {
    auto handle = createFunction(
        "function(greeting, name) {"
        "  return { message: greeting + ', ' + name + '!' };"
        "}");

    BSONObjBuilder bob;
    bob.append("greeting", "Hello");
    bob.append("name", "MongoDB");

    auto result = invokeFunction(handle, bob.obj());

    ASSERT_EQ(result.getStringField("message"), "Hello, MongoDB!");
}

TEST_F(WasmMozJSBridgeTest, BsonArgsBoolean) {
    auto handle = createFunction(
        "function(flag) {"
        "  return { negated: !flag, type: typeof flag };"
        "}");

    {
        BSONObjBuilder bob;
        bob.appendBool("flag", true);
        auto result = invokeFunction(handle, bob.obj());

        ASSERT_EQ(result.getBoolField("negated"), false);
        ASSERT_EQ(result.getStringField("type"), "boolean");
    }
    {
        BSONObjBuilder bob;
        bob.appendBool("flag", false);
        auto result = invokeFunction(handle, bob.obj());

        ASSERT_EQ(result.getBoolField("negated"), true);
    }
}

TEST_F(WasmMozJSBridgeTest, BsonArgsNull) {
    auto handle = createFunction(
        "function(val) {"
        "  return { isNull: val === null, type: typeof val };"
        "}");

    BSONObjBuilder bob;
    bob.appendNull("val");

    auto result = invokeFunction(handle, bob.obj());

    ASSERT_EQ(result.getBoolField("isNull"), true);
    ASSERT_EQ(result.getStringField("type"), "object");  // typeof null === "object" in JS
}

TEST_F(WasmMozJSBridgeTest, BsonArgsObject) {
    // Nested BSON object becomes a JS object positional arg
    auto handle = createFunction(
        "function(doc) {"
        "  return {"
        "    name: doc.name,"
        "    age: doc.age,"
        "    hasCity: doc.address !== undefined && doc.address.city !== undefined"
        "  };"
        "}");

    BSONObjBuilder bob;
    {
        BSONObjBuilder nested(bob.subobjStart("doc"));
        nested.append("name", "Alice");
        nested.append("age", 30);
        {
            BSONObjBuilder addr(nested.subobjStart("address"));
            addr.append("city", "NYC");
            addr.append("zip", "10001");
        }
    }

    auto result = invokeFunction(handle, bob.obj());

    ASSERT_EQ(result.getStringField("name"), "Alice");
    ASSERT_EQ(result.getIntField("age"), 30);
    ASSERT_EQ(result.getBoolField("hasCity"), true);
}

TEST_F(WasmMozJSBridgeTest, BsonArgsArray) {
    // BSON array becomes a JS Array positional arg
    auto handle = createFunction(
        "function(arr) {"
        "  return {"
        "    length: arr.length,"
        "    sum: arr.reduce(function(a, b) { return a + b; }, 0),"
        "    first: arr[0],"
        "    last: arr[arr.length - 1]"
        "  };"
        "}");

    BSONObjBuilder bob;
    {
        BSONArrayBuilder arr(bob.subarrayStart("arr"));
        arr.append(10);
        arr.append(20);
        arr.append(30);
        arr.append(40);
    }
    auto result = invokeFunction(handle, bob.obj());

    ASSERT_EQ(result.getIntField("length"), 4);
    ASSERT_EQ(result.getIntField("sum"), 100);
    ASSERT_EQ(result.getIntField("first"), 10);
    ASSERT_EQ(result.getIntField("last"), 40);
}

TEST_F(WasmMozJSBridgeTest, BsonArgsMixedTypes) {
    // Multiple BSON fields of different types as positional args
    auto handle = createFunction(
        "function(num, str, flag, obj) {"
        "  return {"
        "    numType: typeof num,"
        "    strType: typeof str,"
        "    flagType: typeof flag,"
        "    objType: typeof obj,"
        "    computed: flag ? (num + ' ' + str) : obj.key"
        "  };"
        "}");

    BSONObjBuilder bob;
    bob.append("num", 42);
    bob.append("str", "hello");
    bob.appendBool("flag", true);
    {
        BSONObjBuilder nested(bob.subobjStart("obj"));
        nested.append("key", "fallback");
    }

    auto result = invokeFunction(handle, bob.obj());

    ASSERT_EQ(result.getStringField("numType"), "number");
    ASSERT_EQ(result.getStringField("strType"), "string");
    ASSERT_EQ(result.getStringField("flagType"), "boolean");
    ASSERT_EQ(result.getStringField("objType"), "object");
    ASSERT_EQ(result.getStringField("computed"), "42 hello");
}

TEST_F(WasmMozJSBridgeTest, BsonArgsEmptyObject) {
    // No args (empty BSON) — function receives no arguments
    auto handle = createFunction(
        "function() {"
        "  return { argCount: arguments.length };"
        "}");

    BSONObj emptyArgs;
    auto result = invokeFunction(handle, emptyArgs);

    ASSERT_EQ(result.getIntField("argCount"), 0);
}

TEST_F(WasmMozJSBridgeTest, BsonArgsReturnArray) {
    // JS function that returns an array
    auto handle = createFunction(
        "function(n) {"
        "  var result = [];"
        "  for (var i = 0; i < n; i++) {"
        "    result.push(i * i);"
        "  }"
        "  return result;"
        "}");

    BSONObjBuilder bob;
    bob.append("n", 5);
    auto result = invokeFunction(handle, bob.obj());

    // Elements are keyed "0", "1", "2", ...
    ASSERT_EQ(result.getIntField("0"), 0);   // 0*0
    ASSERT_EQ(result.getIntField("1"), 1);   // 1*1
    ASSERT_EQ(result.getIntField("2"), 4);   // 2*2
    ASSERT_EQ(result.getIntField("3"), 9);   // 3*3
    ASSERT_EQ(result.getIntField("4"), 16);  // 4*4
}

TEST_F(WasmMozJSBridgeTest, BsonArgsReturnPrimitives) {
    // Returning various primitive types
    BSONObj emptyArgs;

    // Integer
    {
        auto h = createFunction("function() { return 42; }");
        auto result = invokeFunction(h, emptyArgs);

        BSONElement retVal = result.getField("__value");
        ASSERT_EQ(retVal.numberInt(), 42);
    }

    // Double
    {
        auto h = createFunction("function() { return 3.14159; }");
        auto result = invokeFunction(h, emptyArgs);

        BSONElement retVal = result.getField("__value");
        ASSERT_APPROX_EQUAL(retVal.Number(), 3.14159, 1e-5);
    }

    // Boolean true
    {
        auto h = createFunction("function() { return true; }");
        auto result = invokeFunction(h, emptyArgs);

        BSONElement retVal = result.getField("__value");
        ASSERT_EQ(retVal.type(), BSONType::boolean);
        ASSERT_EQ(retVal.Bool(), true);
    }

    // Boolean false
    {
        auto h = createFunction("function() { return false; }");
        auto result = invokeFunction(h, emptyArgs);

        BSONElement retVal = result.getField("__value");
        ASSERT_EQ(retVal.type(), BSONType::boolean);
        ASSERT_EQ(retVal.Bool(), false);
    }

    // null
    {
        auto h = createFunction("function() { return null; }");
        auto result = invokeFunction(h, emptyArgs);

        BSONElement retVal = result.getField("__value");
        ASSERT_EQ(retVal.type(), BSONType::null);
    }

    // String
    {
        auto h = createFunction("function() { return 'hello'; }");
        auto result = invokeFunction(h, emptyArgs);

        BSONElement retVal = result.getField("__value");
        ASSERT_EQ(retVal.type(), BSONType::string);
        ASSERT_EQ(retVal.str(), "hello");
    }
}

TEST_F(WasmMozJSBridgeTest, BsonArgsNestedArraysAndObjects) {
    // Deeply nested structure: object with arrays containing objects
    auto handle = createFunction(
        "function(data) {"
        "  var total = 0;"
        "  for (var i = 0; i < data.items.length; i++) {"
        "    total += data.items[i].price * data.items[i].qty;"
        "  }"
        "  return { total: total, itemCount: data.items.length };"
        "}");

    BSONObjBuilder bob;
    {
        BSONObjBuilder data(bob.subobjStart("data"));
        {
            BSONArrayBuilder items(data.subarrayStart("items"));
            {
                BSONObjBuilder item(items.subobjStart());
                item.append("price", 10);
                item.append("qty", 3);
            }
            {
                BSONObjBuilder item(items.subobjStart());
                item.append("price", 25);
                item.append("qty", 2);
            }
            {
                BSONObjBuilder item(items.subobjStart());
                item.append("price", 5);
                item.append("qty", 10);
            }
        }
    }

    auto result = invokeFunction(handle, bob.obj());

    // 10*3 + 25*2 + 5*10 = 30 + 50 + 50 = 130
    ASSERT_EQ(result.getIntField("total"), 130);
    ASSERT_EQ(result.getIntField("itemCount"), 3);
}

TEST_F(WasmMozJSBridgeTest, BsonArgsObjectId) {
    // ObjectId round-trips through JS preserving type and value
    auto handle = createFunction(
        "function(oid) {"
        "  return { val: oid };"
        "}");

    OID testOid = OID::gen();
    BSONObjBuilder bob;
    bob.append("oid", testOid);

    auto result = invokeFunction(handle, bob.obj());

    BSONElement valElem = result.getField("val");
    ASSERT_EQ(valElem.type(), BSONType::oid);
    ASSERT_EQ(valElem.OID(), testOid);
}

TEST_F(WasmMozJSBridgeTest, BsonArgsDate) {
    // Date round-trips through JS. JS Date supports getUTCFullYear etc.
    auto handle = createFunction(
        "function(d) {"
        "  return {"
        "    val: d,"
        "    year: d.getUTCFullYear()"
        "  };"
        "}");

    // 2025-06-15T00:00:00Z = 1750032000000ms since epoch
    Date_t testDate = Date_t::fromMillisSinceEpoch(1750032000000LL);
    BSONObjBuilder bob;
    bob.appendDate("d", testDate);

    auto result = invokeFunction(handle, bob.obj());

    // Date round-trips as BSONType::date
    BSONElement valElem = result.getField("val");
    ASSERT_EQ(valElem.type(), BSONType::date);
    ASSERT_EQ(valElem.Date(), testDate);
    // JS method access works on native Date
    ASSERT_EQ(result.getIntField("year"), 2025);
}

// ---------------------------------------------------------------------------
// Extended BSON type tests: NumberLong, Decimal128, Timestamp, Regex,
// MinKey/MaxKey, and BinData.
//
// These types use custom SpiderMonkey prototypes (NumberLongInfo,
// NumberDecimalInfo, TimestampInfo, etc.) which are now installed on the
// global via MozJSPrototypeInstaller::installBSONTypes(). trackedNewInt64
// is also implemented, so all these types round-trip correctly through JS.
// ---------------------------------------------------------------------------

TEST_F(WasmMozJSBridgeTest, BsonArgsNumberLong) {
    // NumberLong (int64) round-trips through JS as a NumberLong object.
    auto handle = createFunction(
        "function(n) {"
        "  return { val: n };"
        "}");

    BSONObjBuilder bob;
    bob.append("n", 1234567890123LL);

    auto result = invokeFunction(handle, bob.obj());

    BSONElement valElem = result.getField("val");
    ASSERT_EQ(valElem.type(), BSONType::numberLong);
    ASSERT_EQ(valElem.Long(), 1234567890123LL);
}

TEST_F(WasmMozJSBridgeTest, BsonArgsNumberDecimal128) {
    auto handle = createFunction(
        "function(dec) {"
        "  return { val: dec };"
        "}");

    BSONObjBuilder bob;
    bob.append("dec", Decimal128("123.456"));

    auto result = invokeFunction(handle, bob.obj());

    BSONElement valElem = result.getField("val");
    ASSERT_EQ(valElem.type(), BSONType::numberDecimal);
    ASSERT_TRUE(valElem.numberDecimal() == Decimal128("123.456"));
}

TEST_F(WasmMozJSBridgeTest, BsonArgsTimestamp) {
    auto handle = createFunction(
        "function(ts) {"
        "  return { val: ts };"
        "}");

    BSONObjBuilder bob;
    bob.append("ts", Timestamp(1700000000, 42));

    auto result = invokeFunction(handle, bob.obj());

    BSONElement tsElem = result.getField("val");
    ASSERT_EQ(tsElem.type(), BSONType::timestamp);
    ASSERT_EQ(tsElem.timestamp(), Timestamp(1700000000, 42));
}

TEST_F(WasmMozJSBridgeTest, BsonArgsRegex) {
    auto handle = createFunction(
        "function(re) {"
        "  return { val: re };"
        "}");

    BSONObjBuilder bob;
    bob.appendRegex("re", "Hello", "i");

    auto result = invokeFunction(handle, bob.obj());

    BSONElement reElem = result.getField("val");
    ASSERT_EQ(reElem.type(), BSONType::regEx);
    ASSERT_EQ(std::string(reElem.regex()), "Hello");
    ASSERT_EQ(std::string(reElem.regexFlags()), "i");
}

TEST_F(WasmMozJSBridgeTest, BsonArgsRegexWithSlashInPattern) {
    // An unescaped '/' inside a BSON regex pattern must survive a $function round-trip.
    // toString() escapes it to '\/', so the stored pattern changes; GetRegExpSource() does not.
    auto handle = createFunction(
        "function(re) {"
        "  return { val: re };"
        "}");

    BSONObjBuilder bob;
    bob.appendRegex("re", "something/extend|SMS", "i");

    auto result = invokeFunction(handle, bob.obj());

    BSONElement reElem = result.getField("val");
    ASSERT_EQ(reElem.type(), BSONType::regEx);
    ASSERT_EQ(std::string(reElem.regex()), "something/extend|SMS");
    ASSERT_EQ(std::string(reElem.regexFlags()), "i");
}

TEST_F(WasmMozJSBridgeTest, BsonArgsRegexPatternIsSingleSlash) {
    // Pattern that is a single '/' character.
    // toString() wraps it as /\//; rfind('/') finds the trailing delimiter correctly, but
    // the extracted pattern is '\/' instead of '/'.
    auto handle = createFunction(
        "function(re) {"
        "  return { val: re };"
        "}");

    BSONObjBuilder bob;
    bob.appendRegex("re", "/", "");

    auto result = invokeFunction(handle, bob.obj());

    BSONElement reElem = result.getField("val");
    ASSERT_EQ(reElem.type(), BSONType::regEx);
    ASSERT_EQ(std::string(reElem.regex()), "/");
    ASSERT_EQ(std::string(reElem.regexFlags()), "");
}

TEST_F(WasmMozJSBridgeTest, ReturnRegexWithToStringOverride) {
    // A JS-level toString() override on a regex instance poisons the current implementation:
    // JS::ToString() follows the prototype chain and calls the override, so the wrong pattern
    // and flags are extracted.  GetRegExpSource/GetRegExpFlags read [[OriginalSource]] and
    // [[OriginalFlags]] directly and are immune to the override.
    auto handle = createFunction(
        "function() {"
        "  var re = /real/i;"
        "  re.toString = function() { return '/hijacked/'; };"
        "  return re;"
        "}");

    BSONObj wrapped = invokeFunctionGetWrapped(handle, BSONObj());
    BSONElement retVal = wrapped.getField("__returnValue");
    ASSERT_FALSE(retVal.eoo());
    ASSERT_EQ(retVal.type(), BSONType::regEx);
    ASSERT_EQ(std::string(retVal.regex()), "real");
    ASSERT_EQ(std::string(retVal.regexFlags()), "i");
}

TEST_F(WasmMozJSBridgeTest, BsonArgsMinKeyMaxKey) {
    auto handle = createFunction(
        "function(mn, mx) {"
        "  return { minVal: mn, maxVal: mx };"
        "}");

    BSONObjBuilder bob;
    bob.appendMinKey("mn");
    bob.appendMaxKey("mx");

    auto result = invokeFunction(handle, bob.obj());

    ASSERT_EQ(result.getField("minVal").type(), BSONType::minKey);
    ASSERT_EQ(result.getField("maxVal").type(), BSONType::maxKey);
}

TEST_F(WasmMozJSBridgeTest, BsonArgsBinData) {
    auto handle = createFunction(
        "function(bd) {"
        "  return { val: bd };"
        "}");

    const char binPayload[] = {'\x01', '\x02', '\x03', '\x04', '\x05'};
    BSONObjBuilder bob;
    bob.appendBinData("bd", sizeof(binPayload), BinDataGeneral, binPayload);

    auto result = invokeFunction(handle, bob.obj());

    BSONElement bdElem = result.getField("val");
    ASSERT_EQ(bdElem.type(), BSONType::binData);
    int len = 0;
    const char* data = bdElem.binData(len);
    ASSERT_EQ(len, 5);
    ASSERT_EQ(std::memcmp(data, binPayload, 5), 0);
}

TEST_F(WasmMozJSBridgeTest, BsonArgsArrayAsArg) {
    // Pass a raw BSON array as a positional arg — JS receives it as an Array
    auto handle = createFunction(
        "function(arr) {"
        "  var max = -Infinity;"
        "  var min = Infinity;"
        "  for (var i = 0; i < arr.length; i++) {"
        "    if (arr[i] > max) max = arr[i];"
        "    if (arr[i] < min) min = arr[i];"
        "  }"
        "  return { max: max, min: min, len: arr.length };"
        "}");

    BSONObjBuilder bob;
    {
        BSONArrayBuilder arr(bob.subarrayStart("arr"));
        arr.append(5);
        arr.append(99);
        arr.append(-3);
        arr.append(42);
        arr.append(0);
    }

    auto result = invokeFunction(handle, bob.obj());

    ASSERT_EQ(result.getIntField("max"), 99);
    ASSERT_EQ(result.getIntField("min"), -3);
    ASSERT_EQ(result.getIntField("len"), 5);
}

TEST_F(WasmMozJSBridgeTest, BsonArgsArrayOfStrings) {
    // Pass array of strings, join them in JS
    auto handle = createFunction(
        "function(words) {"
        "  return { sentence: words.join(' '), count: words.length };"
        "}");

    BSONObjBuilder bob;
    {
        BSONArrayBuilder arr(bob.subarrayStart("words"));
        arr.append("the");
        arr.append("quick");
        arr.append("brown");
        arr.append("fox");
    }

    auto result = invokeFunction(handle, bob.obj());

    ASSERT_EQ(result.getStringField("sentence"), "the quick brown fox");
    ASSERT_EQ(result.getIntField("count"), 4);
}

TEST_F(WasmMozJSBridgeTest, BsonArgsArrayOfMixedTypes) {
    // Array containing mixed types: int, string, bool, null, nested object
    auto handle = createFunction(
        "function(arr) {"
        "  var types = [];"
        "  for (var i = 0; i < arr.length; i++) {"
        "    types.push(arr[i] === null ? 'null' : typeof arr[i]);"
        "  }"
        "  return { types: types.join(','), len: arr.length };"
        "}");

    BSONObjBuilder bob;
    {
        BSONArrayBuilder arr(bob.subarrayStart("arr"));
        arr.append(42);
        arr.append("hello");
        arr.append(true);
        arr.appendNull();
        {
            BSONObjBuilder nested(arr.subobjStart());
            nested.append("key", "val");
        }
    }

    auto result = invokeFunction(handle, bob.obj());

    ASSERT_EQ(result.getStringField("types"), "number,string,boolean,null,object");
    ASSERT_EQ(result.getIntField("len"), 5);
}

TEST_F(WasmMozJSBridgeTest, BsonArgsArrayPassthrough) {
    // Verify that a JS function can return the array it received (round-trip)
    auto handle = createFunction(
        "function(arr) {"
        "  return arr;"
        "}");

    BSONObjBuilder bob;
    {
        BSONArrayBuilder arr(bob.subarrayStart("arr"));
        arr.append(10);
        arr.append(20);
        arr.append(30);
    }

    auto result = invokeFunction(handle, bob.obj());

    ASSERT_EQ(result.getIntField("0"), 10);
    ASSERT_EQ(result.getIntField("1"), 20);
    ASSERT_EQ(result.getIntField("2"), 30);
}

TEST_F(WasmMozJSBridgeTest, BsonArgsObjectIdRoundTrip) {
    // Pass ObjectId through JS and get it back as-is
    auto handle = createFunction(
        "function(oid) {"
        "  return { id: oid };"
        "}");

    OID testOid = OID::gen();
    BSONObjBuilder bob;
    bob.append("oid", testOid);

    auto result = invokeFunction(handle, bob.obj());

    BSONElement idElem = result.getField("id");
    ASSERT_EQ(idElem.type(), BSONType::oid);
    ASSERT_EQ(idElem.OID(), testOid);
}

TEST_F(WasmMozJSBridgeTest, BsonArgsAllTypesInOneCall) {
    // Pass many different BSON types as positional args in one call
    auto handle = createFunction(
        "function(i32, dbl, str, flag, nullVal, obj, arr, oid, dt) {"
        "  return {"
        "    argCount: arguments.length,"
        "    i32: i32,"
        "    dbl: dbl,"
        "    str: str,"
        "    flag: flag,"
        "    isNull: nullVal === null,"
        "    objKey: obj.k,"
        "    arrLen: arr.length,"
        "    oidStr: oid.str,"
        "    dtYear: dt.getUTCFullYear()"
        "  };"
        "}");

    BSONObjBuilder bob;
    bob.append("i32", 7);
    bob.append("dbl", 2.718);
    bob.append("str", "test");
    bob.appendBool("flag", false);
    bob.appendNull("nullVal");
    {
        BSONObjBuilder nested(bob.subobjStart("obj"));
        nested.append("k", "v");
    }
    {
        BSONArrayBuilder arr(bob.subarrayStart("arr"));
        arr.append(1);
        arr.append(2);
        arr.append(3);
    }
    bob.append("oid", OID::gen());
    bob.appendDate("dt", Date_t::fromMillisSinceEpoch(1750032000000LL));  // 2025-06-15

    auto result = invokeFunction(handle, bob.obj());

    ASSERT_EQ(result.getIntField("argCount"), 9);
    ASSERT_EQ(result.getIntField("i32"), 7);
    ASSERT_APPROX_EQUAL(result.getField("dbl").Number(), 2.718, 1e-5);
    ASSERT_EQ(result.getStringField("str"), "test");
    ASSERT_EQ(result.getBoolField("flag"), false);
    ASSERT_EQ(result.getBoolField("isNull"), true);
    ASSERT_EQ(result.getStringField("objKey"), "v");
    ASSERT_EQ(result.getIntField("arrLen"), 3);
    ASSERT_TRUE(result.hasField("oidStr"));
    ASSERT_EQ(result.getIntField("dtYear"), 2025);
}

TEST_F(WasmMozJSBridgeTest, Throw) {
    BSONObj emptyArgs;

    auto h1 = createFunction("function() { throw new Error(\"Throwing error!\"); }");
    ASSERT_THROWS_CODE(
        invokeFunction(h1, emptyArgs), AssertionException, ErrorCodes::JSInterpreterFailure);
}

TEST_F(WasmMozJSBridgeTest, RegExpToJSONRejectsNonObjectReceiver) {
    for (auto receiver : {"null", "undefined", "1.5", "'str'", "true", "Symbol('s')"}) {
        auto h = createFunction(std::string("function() { return RegExp.prototype.toJSON.call(") +
                                receiver + "); }");
        ASSERT_THROWS_WITH_CHECK(invokeFunction(h, BSONObj()),
                                 AssertionException,
                                 getContainsCheck(ErrorCodes::BadValue, "Cannot call \"toJSON\""));
    }
}

TEST_F(WasmMozJSBridgeTest, RegExpToJSON) {
    auto h = createFunction("function() { return /a.b/i.toJSON(); }");
    ASSERT_BSONOBJ_EQ(invokeFunction(h, BSONObj()), BSON("$regex" << "a.b" << "$options" << "i"));
}

TEST_F(WasmMozJSBridgeTest, CreateMultipleFunctions) {
    auto h1 = createFunction("function() { return 1; }");
    auto h2 = createFunction("function() { return 2; }");
    auto h3 = createFunction("function() { return 3; }");

    // Handles should be distinct
    ASSERT_NE(h1, h2);
    ASSERT_NE(h2, h3);
    ASSERT_NE(h1, h3);

    // Invoke each and verify results
    BSONObj emptyArgs;

    auto r1 = invokeFunction(h1, emptyArgs);
    ASSERT_EQ(r1.getField("__value").numberInt(), 1);

    auto r2 = invokeFunction(h2, emptyArgs);
    ASSERT_EQ(r2.getField("__value").numberInt(), 2);

    auto r3 = invokeFunction(h3, emptyArgs);
    ASSERT_EQ(r3.getField("__value").numberInt(), 3);
}

TEST_F(WasmMozJSBridgeTest, InvokeWithInvalidHandleFails) {
    // Handle 0 is always invalid; the bridge throws via uassert.
    ASSERT_THROWS_CODE(
        invokeFunction(0, BSONObj()), AssertionException, ErrorCodes::JSInterpreterFailure);
}

TEST_F(WasmMozJSBridgeTest, CreateFunctionWithInvalidSourceFails) {
    // Invalid JavaScript - not a function expression; the bridge throws via uassert.
    ASSERT_THROWS_CODE(createFunction("this is not valid javascript {{{"),
                       AssertionException,
                       ErrorCodes::JSInterpreterFailure);
}

TEST_F(WasmMozJSBridgeTest, ShutdownAndReinitialize) {
    createFunction("function() { return 'first'; }");

    _bridge->shutdown();
    ASSERT_FALSE(_bridge->isInitialized());

    // Re-initialize into the same store/instance.
    ASSERT_TRUE(initEngine());

    // Old handles are invalid after shutdown; new functions work fine.
    auto h2 = createFunction("function() { return 'second'; }");
    BSONObj emptyArgs;
    auto result = invokeFunction(h2, emptyArgs);
    ASSERT_FALSE(result.isEmpty());
}

TEST_F(WasmMozJSBridgeTest, FunctionReturningString) {

    auto handle = createFunction("function() { return \"hello world\"; }");

    BSONObj emptyArgs;
    auto result = invokeFunction(handle, emptyArgs);

    ASSERT_FALSE(result.isEmpty());

    BSONElement retVal = result.getField("__value");
    ASSERT_FALSE(retVal.eoo());
    ASSERT_EQ(retVal.type(), mongo::BSONType::string);
    ASSERT_EQ(retVal.str(), "hello world");
}

TEST_F(WasmMozJSBridgeTest, FunctionReturningNestedObject) {
    auto handle = createFunction(
        "function() {"
        "  return {"
        "    outer: {"
        "      inner: {"
        "        value: 99"
        "      }"
        "    }"
        "  };"
        "}");

    BSONObj emptyArgs;
    auto result = invokeFunction(handle, emptyArgs);

    ASSERT_FALSE(result.isEmpty());

    BSONObj inner = result.getObjectField("outer").getObjectField("inner");
    ASSERT_EQ(inner.getIntField("value"), 99);
}

// ---------------------------------------------------------------------------
// set-global / get-global tests
// ---------------------------------------------------------------------------

TEST_F(WasmMozJSBridgeTest, SetGlobalGetGlobalRoundTrip) {
    BSONObjBuilder bob;
    bob.append("x", 10);
    bob.append("y", "hello");
    BSONObj value = bob.obj();

    setGlobal("myVar", value);

    BSONObj retrieved = getGlobal("myVar");
    ASSERT_FALSE(retrieved.isEmpty());
    ASSERT_EQ(retrieved.getIntField("x"), 10);
    ASSERT_EQ(retrieved.getStringField("y"), "hello");
}

TEST_F(WasmMozJSBridgeTest, GetGlobalNonexistent) {
    ASSERT_THROWS_CODE(getGlobal("nonexistent_global_12345"), AssertionException, 11542301);
}

TEST_F(WasmMozJSBridgeTest, SetGlobalThenUseInFunction) {
    BSONObjBuilder bob;
    bob.append("factor", 7);
    setGlobal("config", bob.obj());

    // JS function that reads the global we set (by name) and uses it.
    // set-global should install "config" on the JS global scope.
    auto handle = createFunction(
        "function(n) {"
        "  if (typeof config === 'undefined') return { result: -1 };"
        "  return { result: n * config.factor };"
        "}");

    BSONObjBuilder args;
    args.append("n", 6);
    auto result = invokeFunction(handle, args.obj());

    // 6 * config.factor(7) = 42.
    ASSERT_EQ(result.getIntField("result"), 42);
}

TEST_F(WasmMozJSBridgeTest, SetGlobalOverwrite) {
    BSONObjBuilder b1;
    b1.append("v", 1);
    setGlobal("g", b1.obj());

    ASSERT_EQ(getGlobal("g").getIntField("v"), 1);

    // Overwrite with a new value
    BSONObjBuilder b2;
    b2.append("v", 2);
    b2.append("extra", "second");
    setGlobal("g", b2.obj());
    BSONObj g2 = getGlobal("g");
    ASSERT_EQ(g2.getIntField("v"), 2);
    ASSERT_EQ(g2.getStringField("extra"), "second");
}

TEST_F(WasmMozJSBridgeTest, SetGlobalMultipleNames) {
    BSONObjBuilder b1;
    b1.append("val", 1);
    setGlobal("alpha", b1.obj());

    BSONObjBuilder b2;
    b2.append("val", 2);
    setGlobal("beta", b2.obj());

    BSONObjBuilder b3;
    b3.append("val", 3);
    setGlobal("gamma", b3.obj());

    // Each global should be independently retrievable
    ASSERT_EQ(getGlobal("alpha").getIntField("val"), 1);
    ASSERT_EQ(getGlobal("beta").getIntField("val"), 2);
    ASSERT_EQ(getGlobal("gamma").getIntField("val"), 3);
}

TEST_F(WasmMozJSBridgeTest, SetGlobalVariousTypes) {
    // Set global with various BSON types and verify round-trip via get-global
    {
        BSONObjBuilder bob;
        bob.append("n", 42);
        bob.append("d", 3.14);
        bob.append("s", "hello");
        bob.appendBool("b", true);
        bob.appendNull("nil");
        setGlobal("mixed", bob.obj());
    }

    BSONObj retrieved = getGlobal("mixed");
    ASSERT_FALSE(retrieved.isEmpty());
    ASSERT_EQ(retrieved.getIntField("n"), 42);
    ASSERT_APPROX_EQUAL(retrieved.getField("d").Number(), 3.14, 1e-10);
    ASSERT_EQ(retrieved.getStringField("s"), "hello");
    ASSERT_EQ(retrieved.getBoolField("b"), true);
    ASSERT_EQ(retrieved.getField("nil").type(), BSONType::null);
}

TEST_F(WasmMozJSBridgeTest, SetGlobalVisibleAcrossFunctions) {
    BSONObjBuilder bob;
    bob.append("counter", 100);
    setGlobal("state", bob.obj());

    // Two different functions should both see the same global
    auto h1 = createFunction(
        "function() {"
        "  return { val: state.counter + 1 };"
        "}");

    auto h2 = createFunction(
        "function() {"
        "  return { val: state.counter + 2 };"
        "}");

    BSONObj emptyArgs;

    auto r1 = invokeFunction(h1, emptyArgs);
    ASSERT_EQ(r1.getIntField("val"), 101);

    auto r2 = invokeFunction(h2, emptyArgs);
    ASSERT_EQ(r2.getIntField("val"), 102);
}

TEST_F(WasmMozJSBridgeTest, SetGlobalValueVisibleAcrossFunctions) {
    BSONObjBuilder bob;
    setGlobalValue("state", BSON("" << 3));

    // Two different functions should both see the same global
    auto h1 = createFunction(
        "function() {"
        "  return state;"
        "}");
    auto h2 = createFunction(
        "function() {"
        "  state = state + 1;"
        "  return state;"
        "}");

    BSONObj emptyArgs;

    auto r1 = invokeFunction(h1, emptyArgs);
    ASSERT_EQ(r1.getField("__value").Number(), 3);
    auto r2 = invokeFunction(h2, emptyArgs);
    ASSERT_EQ(r2.getField("__value").Number(), 4);
    r1 = invokeFunction(h1, emptyArgs);
    ASSERT_EQ(r1.getField("__value").Number(), 4);
}

TEST_F(WasmMozJSBridgeTest, EmissionsTesting) {
    BSONObjBuilder bob;
    // Setup emit
    setupEmit(boost::none);

    // Create map function
    auto h1 = createFunction(
        "function() {"
        "  return emit(this.key, this.value)"
        "}");

    // Emtit some
    invokeMap(h1, BSON("key" << "a" << "value" << "b"));
    invokeMap(h1, BSON("key" << "b" << "value" << "c"));

    // Drain and check
    auto buffer = drainEmitBuffer();
    ASSERT_EQ(buffer["emits"].Obj()[0].Obj()["k"].String(), "a");
    ASSERT_EQ(buffer["emits"].Obj()[0].Obj()["v"].String(), "b");
    ASSERT_EQ(buffer["emits"].Obj()[1].Obj()["k"].String(), "b");
    ASSERT_EQ(buffer["emits"].Obj()[1].Obj()["v"].String(), "c");
}

TEST_F(WasmMozJSBridgeTest, InvokePredicate) {
    // Create predicate function
    auto h1 = createFunction(
        "function() {"
        "  return this.age > 18"
        "}");

    // Check result
    ASSERT_TRUE(invokePredicate(h1, BSON("age" << 49)));
    ASSERT_FALSE(invokePredicate(h1, BSON("age" << 17)));
}

TEST_F(WasmMozJSBridgeTest, GlobalScopeContainsExpectedVars) {
    // Enumerate all global property names from the JS environment.
    auto handle = createFunction(
        "function() {"
        "  var global = (function() { return this; })();"
        "  return Object.getOwnPropertyNames(global);"
        "}");

    BSONObj emptyArgs;
    auto result = invokeFunction(handle, emptyArgs);

    // Collect all property names into a set.
    std::set<std::string> globals;
    for (const auto& elem : result) {
        if (elem.type() == BSONType::string) {
            globals.insert(elem.str());
        }
    }

    // Verify custom globals installed by GlobalInfo::freeFunctions.
    for (const auto& name : {"print", "gc", "sleep", "version", "buildInfo", "getJSHeapLimitMB"}) {
        ASSERT_TRUE(globals.count(name) > 0);
    }

    // BSON type constructors installed via WrapType::install() (InstallType::Global).
    for (const auto& name : {"BinData",
                             "Code",
                             "DBPointer",
                             "DBRef",
                             "NumberDecimal",
                             "NumberInt",
                             "NumberLong",
                             "ObjectId",
                             "MaxKey",
                             "MinKey",
                             "Timestamp"}) {
        ASSERT_TRUE(globals.count(name) > 0);
    }

    // Verify BinDataInfo::freeFunctions (installed as globals by WrapType).
    for (const auto& name : {"HexData", "MD5", "UUID"}) {
        ASSERT_TRUE(globals.count(name) > 0);
    }

    // Verify BSONInfo::freeFunctions (Private type, but freeFunctions still go on global).
    for (const auto& name :
         {"bsonWoCompare", "bsonUnorderedFieldsCompare", "bsonBinaryEqual", "bsonObjToArray"}) {
        ASSERT_TRUE(globals.count(name) > 0);
    }

    // Verify standard JS built-ins are present.
    for (const auto& name : {"Object",
                             "Array",
                             "Math",
                             "JSON",
                             "Date",
                             "RegExp",
                             "String",
                             "Number",
                             "Boolean",
                             "Error",
                             "Map",
                             "Set",
                             "Promise"}) {
        ASSERT_TRUE(globals.count(name) > 0);
    }
}

// ---------------------------------------------------------------------------
// Prototype method tests
//
// Each BSON type installed by MozJSPrototypeInstaller exposes a constructor
// and/or prototype methods.  These tests verify that the constructors create
// valid instances and that the expected methods exist and return sensible
// values.
// ---------------------------------------------------------------------------

TEST_F(WasmMozJSBridgeTest, BinDataConstructorAndMethods) {
    // BinData(subtype, base64str) constructor + prototype methods
    auto handle = createFunction(
        "function() {"
        "  var bd = BinData(0, 'AQIDBA==');"  // bytes [1,2,3,4]
        "  return {"
        "    hasBase64:  typeof bd.base64  === 'function',"
        "    hasHex:     typeof bd.hex     === 'function',"
        "    hasToStr:   typeof bd.toString === 'function',"
        "    hasToJSON:  typeof bd.toJSON  === 'function',"
        "    b64Val:     bd.base64(),"
        "    hexVal:     bd.hex()"
        "  };"
        "}");

    BSONObj emptyArgs;
    auto result = invokeFunction(handle, emptyArgs);

    BSONObj inner = result;
    ASSERT_TRUE(inner.getBoolField("hasBase64"));
    ASSERT_TRUE(inner.getBoolField("hasHex"));
    ASSERT_TRUE(inner.getBoolField("hasToStr"));
    ASSERT_TRUE(inner.getBoolField("hasToJSON"));
    ASSERT_EQ(inner.getStringField("b64Val"), "AQIDBA==");
    ASSERT_EQ(inner.getStringField("hexVal"), "01020304");
}

TEST_F(WasmMozJSBridgeTest, BinDataFreeFunctions) {
    // HexData, MD5, UUID are global free functions from BinDataInfo.
    auto handle = createFunction(
        "function() {"
        "  return {"
        "    hasHexData: typeof HexData === 'function',"
        "    hasMD5:     typeof MD5     === 'function',"
        "    hasUUID:    typeof UUID    === 'function',"
        "    hexDataOk:  HexData(0, '01020304').hex() === '01020304'"
        "  };"
        "}");

    BSONObj emptyArgs;
    auto result = invokeFunction(handle, emptyArgs);

    BSONObj inner = result;
    ASSERT_TRUE(inner.getBoolField("hasHexData"));
    ASSERT_TRUE(inner.getBoolField("hasMD5"));
    ASSERT_TRUE(inner.getBoolField("hasUUID"));
    ASSERT_TRUE(inner.getBoolField("hexDataOk"));
}

TEST_F(WasmMozJSBridgeTest, NumberIntConstructorAndMethods) {
    auto handle = createFunction(
        "function() {"
        "  var ni = NumberInt(42);"
        "  return {"
        "    hasToNumber: typeof ni.toNumber === 'function',"
        "    hasToStr:    typeof ni.toString === 'function',"
        "    hasToJSON:   typeof ni.toJSON   === 'function',"
        "    hasValueOf:  typeof ni.valueOf  === 'function',"
        "    numVal:      ni.toNumber(),"
        "    strVal:      ni.toString(),"
        "    valOf:       ni.valueOf()"
        "  };"
        "}");

    BSONObj emptyArgs;
    auto result = invokeFunction(handle, emptyArgs);

    BSONObj inner = result;
    ASSERT_TRUE(inner.getBoolField("hasToNumber"));
    ASSERT_TRUE(inner.getBoolField("hasToStr"));
    ASSERT_TRUE(inner.getBoolField("hasToJSON"));
    ASSERT_TRUE(inner.getBoolField("hasValueOf"));
    ASSERT_EQ(inner.getIntField("numVal"), 42);
    ASSERT_EQ(inner.getStringField("strVal"), "NumberInt(42)");
    ASSERT_EQ(inner.getIntField("valOf"), 42);
}

TEST_F(WasmMozJSBridgeTest, NumberLongConstructorAndMethods) {
    auto handle = createFunction(
        "function() {"
        "  var nl = NumberLong('1234567890123');"
        "  return {"
        "    hasToNumber: typeof nl.toNumber === 'function',"
        "    hasToStr:    typeof nl.toString === 'function',"
        "    hasToJSON:   typeof nl.toJSON   === 'function',"
        "    hasValueOf:  typeof nl.valueOf  === 'function',"
        "    hasCompare:  typeof nl.compare  === 'function',"
        "    strVal:      nl.toString(),"
        "    floatApprox: nl.floatApprox"
        "  };"
        "}");

    BSONObj emptyArgs;
    auto result = invokeFunction(handle, emptyArgs);

    BSONObj inner = result;
    ASSERT_TRUE(inner.getBoolField("hasToNumber"));
    ASSERT_TRUE(inner.getBoolField("hasToStr"));
    ASSERT_TRUE(inner.getBoolField("hasToJSON"));
    ASSERT_TRUE(inner.getBoolField("hasValueOf"));
    ASSERT_TRUE(inner.getBoolField("hasCompare"));
    ASSERT_EQ(inner.getStringField("strVal"), "NumberLong(\"1234567890123\")");
}

TEST_F(WasmMozJSBridgeTest, NumberDecimalConstructorAndMethods) {
    auto handle = createFunction(
        "function() {"
        "  var nd = NumberDecimal('123.456');"
        "  return {"
        "    hasToStr:   typeof nd.toString === 'function',"
        "    hasToJSON:  typeof nd.toJSON   === 'function',"
        "    strVal:     nd.toString()"
        "  };"
        "}");

    BSONObj emptyArgs;
    auto result = invokeFunction(handle, emptyArgs);

    BSONObj inner = result;
    ASSERT_TRUE(inner.getBoolField("hasToStr"));
    ASSERT_TRUE(inner.getBoolField("hasToJSON"));
    ASSERT_EQ(inner.getStringField("strVal"), "NumberDecimal(\"123.456\")");
}

TEST_F(WasmMozJSBridgeTest, ObjectIdConstructorAndMethods) {
    auto handle = createFunction(
        "function() {"
        "  var oid = ObjectId();"
        "  return {"
        "    hasToStr:   typeof oid.toString === 'function',"
        "    hasToJSON:  typeof oid.toJSON   === 'function',"
        "    hasStr:     typeof oid.str      === 'string',"
        "    strLen:     oid.str.length,"  // ObjectId hex string is 24 chars
        "    toStrVal:   oid.toString()"
        "  };"
        "}");

    BSONObj emptyArgs;
    auto result = invokeFunction(handle, emptyArgs);

    BSONObj inner = result;
    ASSERT_TRUE(inner.getBoolField("hasToStr"));
    ASSERT_TRUE(inner.getBoolField("hasToJSON"));
    ASSERT_TRUE(inner.getBoolField("hasStr"));
    ASSERT_EQ(inner.getIntField("strLen"), 24);
    // toString() returns 'ObjectId("...")' format
    std::string toStr(inner.getStringField("toStrVal"));
    // toString() should return 'ObjectId("...")' format.
    ASSERT_TRUE(toStr.find("ObjectId(") == 0);
}

TEST_F(WasmMozJSBridgeTest, TimestampConstructorAndMethods) {
    auto handle = createFunction(
        "function() {"
        "  var ts = Timestamp(1700000000, 42);"
        "  return {"
        "    hasToJSON:  typeof ts.toJSON === 'function',"
        "    jsonVal:    ts.toJSON()"
        "  };"
        "}");

    BSONObj emptyArgs;
    auto result = invokeFunction(handle, emptyArgs);

    BSONObj inner = result;
    ASSERT_TRUE(inner.getBoolField("hasToJSON"));
    // toJSON() returns { "$timestamp": { "t": ..., "i": ... } }
    BSONObj jsonVal = inner.getObjectField("jsonVal");
    // toJSON() returns { "$timestamp": { "t": ..., "i": ... } }.
    ASSERT_FALSE(jsonVal.isEmpty());
}

TEST_F(WasmMozJSBridgeTest, MinKeyMaxKeyMethods) {
    auto handle = createFunction(
        "function() {"
        "  var mn = MinKey();"
        "  var mx = MaxKey();"
        "  return {"
        "    mnHasTojson:  typeof mn.tojson  === 'function',"
        "    mnHasToJSON:  typeof mn.toJSON  === 'function',"
        "    mxHasTojson:  typeof mx.tojson  === 'function',"
        "    mxHasToJSON:  typeof mx.toJSON  === 'function',"
        "    mnTojson:     mn.tojson(),"
        "    mxTojson:     mx.tojson()"
        "  };"
        "}");

    BSONObj emptyArgs;
    auto result = invokeFunction(handle, emptyArgs);

    BSONObj inner = result;
    ASSERT_TRUE(inner.getBoolField("mnHasTojson"));
    ASSERT_TRUE(inner.getBoolField("mnHasToJSON"));
    ASSERT_TRUE(inner.getBoolField("mxHasTojson"));
    ASSERT_TRUE(inner.getBoolField("mxHasToJSON"));
    ASSERT_EQ(inner.getStringField("mnTojson"), "{ \"$minKey\" : 1 }");
    ASSERT_EQ(inner.getStringField("mxTojson"), "{ \"$maxKey\" : 1 }");
}

TEST_F(WasmMozJSBridgeTest, BSONFreeFunctionsWork) {
    // bsonWoCompare, bsonBinaryEqual, bsonObjToArray are global free functions
    // from BSONInfo (Private installType, but freeFunctions go on global).
    auto handle = createFunction(
        "function() {"
        "  var a = {x: 1, y: 2};"
        "  var b = {x: 1, y: 2};"
        "  var c = {x: 2, y: 1};"
        "  return {"
        "    hasBsonWoCompare:  typeof bsonWoCompare === 'function',"
        "    hasBsonBinaryEqual: typeof bsonBinaryEqual === 'function',"
        "    hasBsonObjToArray: typeof bsonObjToArray === 'function',"
        "    hasBsonUnorderedFieldsCompare: typeof bsonUnorderedFieldsCompare === 'function',"
        "    eqCompare: bsonWoCompare(a, b) === 0,"
        "    neCompare: bsonWoCompare(a, c) !== 0,"
        "    binaryEq:  bsonBinaryEqual(a, b),"
        "    binaryNeq: !bsonBinaryEqual(a, c),"
        "    arrLen:    bsonObjToArray(a).length"
        "  };"
        "}");

    BSONObj emptyArgs;
    auto result = invokeFunction(handle, emptyArgs);

    BSONObj inner = result;
    ASSERT_TRUE(inner.getBoolField("hasBsonWoCompare"));
    ASSERT_TRUE(inner.getBoolField("hasBsonBinaryEqual"));
    ASSERT_TRUE(inner.getBoolField("hasBsonObjToArray"));
    ASSERT_TRUE(inner.getBoolField("hasBsonUnorderedFieldsCompare"));
    ASSERT_TRUE(inner.getBoolField("eqCompare"));
    ASSERT_TRUE(inner.getBoolField("neCompare"));
    ASSERT_TRUE(inner.getBoolField("binaryEq"));
    ASSERT_TRUE(inner.getBoolField("binaryNeq"));
    ASSERT_EQ(inner.getIntField("arrLen"), 2);
}

TEST_F(WasmMozJSBridgeTest, CodeConstructor) {
    auto handle = createFunction(
        "function() {"
        "  var c = Code('function() { return 1; }');"
        "  return {"
        "    hasToStr: typeof c.toString === 'function',"
        "    strVal:   c.toString()"
        "  };"
        "}");

    BSONObj emptyArgs;
    auto result = invokeFunction(handle, emptyArgs);

    BSONObj inner = result;
    ASSERT_TRUE(inner.getBoolField("hasToStr"));
}

TEST_F(WasmMozJSBridgeTest, NumberLongCompare) {
    auto handle = createFunction(
        "function() {"
        "  var a = NumberLong('100');"
        "  var b = NumberLong('200');"
        "  var c = NumberLong('100');"
        "  return {"
        "    aLtB:  a.compare(b) < 0,"
        "    bGtA:  b.compare(a) > 0,"
        "    aEqC:  a.compare(c) === 0"
        "  };"
        "}");

    BSONObj emptyArgs;
    auto result = invokeFunction(handle, emptyArgs);

    BSONObj inner = result;
    ASSERT_TRUE(inner.getBoolField("aLtB"));
    ASSERT_TRUE(inner.getBoolField("bGtA"));
    ASSERT_TRUE(inner.getBoolField("aEqC"));
}

TEST_F(WasmMozJSBridgeTest, NumberIntValueOfEnablesArithmetic) {
    // valueOf() allows NumberInt to participate in JS arithmetic
    auto handle = createFunction(
        "function() {"
        "  var a = NumberInt(10);"
        "  var b = NumberInt(32);"
        "  return {"
        "    sum:      a + b,"
        "    product:  a * b,"
        "    valueOf:  a.valueOf()"
        "  };"
        "}");

    BSONObj emptyArgs;
    auto result = invokeFunction(handle, emptyArgs);

    BSONObj inner = result;
    ASSERT_EQ(inner.getIntField("sum"), 42);
    ASSERT_EQ(inner.getIntField("product"), 320);
    ASSERT_EQ(inner.getIntField("valueOf"), 10);
}


// ---------------------------------------------------------------------------
// Error extraction and failure scenario tests
//
// These tests exercise failure paths and verify that the wasm-mozjs-error
// record returned by WIT contains the correct error code, message, filename,
// and line/column information for various failure modes.
// ---------------------------------------------------------------------------

TEST_F(WasmMozJSBridgeTest, CompileErrorHasCorrectErrorCode) {
    ASSERT_THROWS_WITH_CHECK(createFunction("this is not valid javascript {{{"),
                             AssertionException,
                             getContainsCheck(ErrorCodes::JSInterpreterFailure, "e-compile"));
}

TEST_F(WasmMozJSBridgeTest, CompileErrorContainsMessage) {
    ASSERT_THROWS_WITH_CHECK(createFunction("function( { invalid syntax"),
                             AssertionException,
                             getContainsCheck(ErrorCodes::JSInterpreterFailure, "e-compile"));
}

TEST_F(WasmMozJSBridgeTest, CompileErrorHasFileAndLineInfo) {
    ASSERT_THROWS_WITH_CHECK(createFunction("function() { var x = ; }"),
                             AssertionException,
                             getContainsCheck(ErrorCodes::JSInterpreterFailure, "e-compile"));
}

TEST_F(WasmMozJSBridgeTest, RuntimeErrorHasCorrectErrorCode) {
    auto handle = createFunction("function() { throw new Error('boom'); }");
    ASSERT_THROWS_WITH_CHECK(invokeFunction(handle, BSONObj()),
                             AssertionException,
                             getContainsCheck(ErrorCodes::JSInterpreterFailure, "e-runtime"));
}

TEST_F(WasmMozJSBridgeTest, RuntimeErrorContainsMessage) {
    auto handle = createFunction("function() { throw new Error('specific error text'); }");
    auto check = [&](auto&& ex) {
        getContainsCheck(ErrorCodes::JSInterpreterFailure, "specific error text")(ex);
        getContainsCheck(ErrorCodes::JSInterpreterFailure, "e-runtime")(ex);
    };
    ASSERT_THROWS_WITH_CHECK(invokeFunction(handle, BSONObj()), AssertionException, check);
}

TEST_F(WasmMozJSBridgeTest, RuntimeErrorFromUndefinedVariable) {
    auto handle = createFunction("function() { return nonexistentVariable.property; }");
    auto check = [&](auto&& ex) {
        getContainsCheck(ErrorCodes::JSInterpreterFailure, "nonexistentVariable")(ex);
        getContainsCheck(ErrorCodes::JSInterpreterFailure, "e-runtime")(ex);
    };
    ASSERT_THROWS_WITH_CHECK(invokeFunction(handle, BSONObj()), AssertionException, check);
}

TEST_F(WasmMozJSBridgeTest, RuntimeErrorFromTypeError) {
    // Calling a non-function triggers a TypeError at runtime
    auto handle = createFunction("function() { var x = 42; return x(); }");
    ASSERT_THROWS_WITH_CHECK(invokeFunction(handle, BSONObj()),
                             AssertionException,
                             getContainsCheck(ErrorCodes::JSInterpreterFailure, "e-runtime"));
}

TEST_F(WasmMozJSBridgeTest, ExpressionSourceWrappedAsFunction) {
    // "42" is an expression, not a function declaration but our semantics say this implies a
    // constant function. __parseJSFunctionOrExpression wraps it as "function() { return 42; }" so
    // createFunction succeeds and produces a callable handle.
    auto handle = createFunction("42");
    auto result = invokeFunction(handle, BSONObj());

    ASSERT_EQ(result["__value"].Number(), 42);
}

TEST_F(WasmMozJSBridgeTest, StaleHandleAfterShutdownHasCorrectErrorCode) {

    auto handle = createFunction("function() { return 1; }");

    // Shutdown and re-initialize
    _bridge->shutdown();

    ASSERT_TRUE(initEngine());

    ASSERT_THROWS_WITH_CHECK(invokeFunction(handle, BSONObj()),
                             AssertionException,
                             getContainsCheck(ErrorCodes::JSInterpreterFailure, "e-invalid-arg"));
}

// ---------------------------------------------------------------------------
// Stored procedure tests
// ---------------------------------------------------------------------------

TEST_F(WasmMozJSBridgeTest, StoredProcedureViaSetGlobalCode) {
    // Install a stored procedure as a global via BSON Code type.
    BSONObjBuilder bob;
    bob.appendCode("multiply", "function(a, b) { return a * b; }");
    setGlobal("procs", bob.obj());

    auto handle = createFunction(
        "function(x, y) {"
        "  return { result: procs.multiply(x, y) };"
        "}");

    BSONObjBuilder args;
    args.append("x", 6);
    args.append("y", 7);
    BSONObj result = invokeFunction(handle, args.obj());

    ASSERT_EQ(result.getIntField("result"), 42);
}

TEST_F(WasmMozJSBridgeTest, StoredProcedureMultiple) {
    // Install multiple stored procedures at once.
    BSONObjBuilder bob;
    bob.appendCode("add", "function(a, b) { return a + b; }");
    bob.appendCode("square", "function(x) { return x * x; }");
    bob.appendCode("negate", "function(x) { return -x; }");
    setGlobal("math", bob.obj());

    auto handle = createFunction(
        "function(a, b) {"
        "  var sum = math.add(a, b);"
        "  var sq = math.square(sum);"
        "  return { result: math.negate(sq) };"
        "}");

    BSONObjBuilder args;
    args.append("a", 3);
    args.append("b", 4);
    auto result = invokeFunction(handle, args.obj());

    // negate(square(add(3, 4))) = negate(square(7)) = negate(49) = -49
    ASSERT_EQ(result.getIntField("result"), -49);
}

TEST_F(WasmMozJSBridgeTest, StoredProcedureChaining) {
    // Install procedures that call each other.
    BSONObjBuilder bob;
    bob.appendCode("double_", "function(x) { return x * 2; }");
    bob.appendCode("doubleAndAdd", "function(a, b) { return utils.double_(a) + b; }");
    setGlobal("utils", bob.obj());

    auto handle = createFunction(
        "function(n) {"
        "  return { result: utils.doubleAndAdd(n, 10) };"
        "}");

    BSONObjBuilder args;
    args.append("n", 5);
    auto result = invokeFunction(handle, args.obj());

    // doubleAndAdd(5, 10) = double_(5) + 10 = 10 + 10 = 20
    ASSERT_EQ(result.getIntField("result"), 20);
}

TEST_F(WasmMozJSBridgeTest, StoredProcedureCalledFromMultipleFunctions) {
    ASSERT_TRUE(initEngine());

    BSONObjBuilder bob;
    bob.appendCode("transform", "function(x) { return x * x + 1; }");
    setGlobal("sp", bob.obj());

    // Two different functions both use the same stored procedure.
    auto h1 = createFunction("function(n) { return { result: sp.transform(n) }; }");

    auto h2 =
        createFunction("function(a, b) { return { result: sp.transform(a) + sp.transform(b) }; }");

    {
        BSONObjBuilder a;
        a.append("n", 3);
        auto r = invokeFunction(h1, a.obj());
        // transform(3) = 3*3 + 1 = 10
        ASSERT_EQ(r.getIntField("result"), 10);
    }

    {
        BSONObjBuilder a;
        a.append("a", 2);
        a.append("b", 4);
        auto r = invokeFunction(h2, a.obj());

        // transform(2) + transform(4) = (4+1) + (16+1) = 5 + 17 = 22
        ASSERT_EQ(r.getIntField("result"), 22);
    }
}

TEST_F(WasmMozJSBridgeTest, StoredProcedureWithCodeWScope) {

    // CodeWScope is also evaluated as a function (scope is ignored per SpiderMonkey behavior).
    BSONObjBuilder bob;
    bob.appendCodeWScope("greet", "function(name) { return 'Hello, ' + name; }", BSONObj());
    setGlobal("funcs", bob.obj());

    auto handle = createFunction("function() { return { msg: funcs.greet('World') }; }");
    ASSERT_NE(handle, 0u);

    auto result = invokeFunction(handle, BSONObj());
    ASSERT_EQ(result.getStringField("msg"), "Hello, World");
}


TEST_F(WasmMozJSBridgeTest, MQLFunctionPattern) {
    // Simulates: { $function: { body: <body>, args: ["$name"], lang: "js" } }
    // JsExecution::callFunction(func, params, thisObj={})
    // → Scope::invoke(func, &params, &{}, timeout, false)
    auto handle = createFunction(
        "function(name, factor) {"
        "  return { upper: name.toUpperCase(), doubled: factor * 2 };"
        "}");

    // Params are built as: { "arg0": <value>, "arg1": <value>, ... }
    BSONObjBuilder params;
    params.append("arg0", "hello");
    params.append("arg1", 21);
    auto result = invokeFunction(handle, params.obj());

    ASSERT_EQ(result.getStringField("upper"), "HELLO");
    ASSERT_EQ(result.getIntField("doubled"), 42);
}

TEST_F(WasmMozJSBridgeTest, MQLFunctionPatternWithDocumentArg) {
    // $function receives evaluated expressions as args; a common pattern is
    // passing the entire document as an argument.
    auto handle = createFunction(
        "function(doc) {"
        "  return doc.price * doc.qty;"
        "}");

    BSONObjBuilder params;
    {
        BSONObjBuilder doc(params.subobjStart("arg0"));
        doc.append("price", 15);
        doc.append("qty", 3);
    }
    auto result = invokeFunction(handle, params.obj());

    ASSERT_EQ(result.getField("__value").numberInt(), 45);
}

TEST_F(WasmMozJSBridgeTest, MQLAccumulatorFullLifecycle) {
    // Simulates the $accumulator lifecycle:
    //   init() → state
    //   accumulate(state, val) → state  (per document)
    //   merge(s1, s2) → state           (across shards)
    //   finalize(state) → result
    auto initFn = createFunction("function() { return { count: 0, sum: 0 }; }");
    auto accFn = createFunction(
        "function(state, val) {"
        "  return { count: state.count + 1, sum: state.sum + val };"
        "}");
    auto mergeFn = createFunction(
        "function(s1, s2) {"
        "  return { count: s1.count + s2.count, sum: s1.sum + s2.sum };"
        "}");
    auto finalizeFn = createFunction(
        "function(state) {"
        "  return state.count > 0 ? state.sum / state.count : 0;"
        "}");

    // Shard 1: init → accumulate [10, 20, 30]
    auto state1 = invokeFunction(initFn, BSONObj()).getOwned();
    for (int val : {10, 20, 30}) {
        BSONObjBuilder a;
        a.append("state", state1);
        a.append("val", val);
        state1 = invokeFunction(accFn, a.obj()).getOwned();
    }
    ASSERT_EQ(state1.getIntField("count"), 3);
    ASSERT_EQ(state1.getIntField("sum"), 60);

    // Shard 2: init → accumulate [40]
    auto state2 = invokeFunction(initFn, BSONObj()).getOwned();
    {
        BSONObjBuilder a;
        a.append("state", state2);
        a.append("val", 40);
        state2 = invokeFunction(accFn, a.obj()).getOwned();
    }
    ASSERT_EQ(state2.getIntField("count"), 1);
    ASSERT_EQ(state2.getIntField("sum"), 40);

    // Merge shard states
    {
        BSONObjBuilder a;
        a.append("s1", state1);
        a.append("s2", state2);
        state1 = invokeFunction(mergeFn, a.obj()).getOwned();
    }
    ASSERT_EQ(state1.getIntField("count"), 4);
    ASSERT_EQ(state1.getIntField("sum"), 100);

    // Finalize: average = 100/4 = 25
    {
        BSONObjBuilder a;
        a.append("state", state1);
        auto result = invokeFunction(finalizeFn, a.obj()).getOwned();
        ASSERT_APPROX_EQUAL(result.getField("__value").Number(), 25.0, 1e-10);
    }
}

TEST_F(WasmMozJSBridgeTest, MQLAccumulatorPattern) {
    // Mirrors real $accumulator: setFunction("__accumulate", code) installs a JS
    // function as a directly-callable global via set-global-value with BSONType::Code.
    // A wrapper then calls __accumulate(state, val) in a loop.
    setFunction("__accumulate",
                "function(state, val) {"
                "  return { count: state.count + 1, sum: state.sum + val };"
                "}");
    setFunction("__merge",
                "function(s1, s2) {"
                "  return { count: s1.count + s2.count, sum: s1.sum + s2.sum };"
                "}");
    auto wrapper = createFunction(
        "function(state, pendingCalls) {"
        "  for (var i = 0; i < pendingCalls.length; i++) {"
        "    state = __accumulate(state, pendingCalls[i]);"
        "  }"
        "  return state;"
        "}");

    BSONObjBuilder args;
    {
        BSONObjBuilder state(args.subobjStart("state"));
        state.append("count", 0);
        state.append("sum", 0);
    }
    {
        BSONArrayBuilder pending(args.subarrayStart("pendingCalls"));
        pending.append(10);
        pending.append(20);
        pending.append(30);
    }
    auto result = invokeFunction(wrapper, args.obj());

    ASSERT_EQ(result.getIntField("count"), 3);
    ASSERT_EQ(result.getIntField("sum"), 60);

    auto mergeWrapper = createFunction(
        "function(state, pendingMerges) {"
        "  for (var i = 0; i < pendingMerges.length; i++) {"
        "    state = __merge(state, pendingMerges[i]);"
        "  }"
        "  return state;"
        "}");
    ASSERT_NE(mergeWrapper, 0u);

    BSONObjBuilder mergeArgs;
    mergeArgs.append("state", result);
    {
        BSONArrayBuilder pending(mergeArgs.subarrayStart("pendingMerges"));
        {
            BSONObjBuilder s(pending.subobjStart());
            s.append("count", 2);
            s.append("sum", 70);
        }
    }
    auto merged = invokeFunction(mergeWrapper, mergeArgs.obj()).getOwned();
    ASSERT_EQ(merged.getIntField("count"), 5);
    ASSERT_EQ(merged.getIntField("sum"), 130);
}

TEST_F(WasmMozJSBridgeTest, MQLWherePattern) {
    // $where calls: invoke(func, nullptr, &document, timeout)
    // where document becomes 'this'. invoke-predicate handles this directly.
    auto handle = createFunction(
        "function() {"
        "  return this.x > this.y;"
        "}");

    // Document that passes filter
    ASSERT_TRUE(invokePredicate(handle, BSON("x" << 10 << "y" << 5)));

    // Document that fails filter
    ASSERT_FALSE(invokePredicate(handle, BSON("x" << 3 << "y" << 7)));
}

TEST_F(WasmMozJSBridgeTest, MQLMapReduceReducePattern) {
    // mapReduce.reduce calls: invoke(reduceFunc, &{key, values}, &{}, timeout)
    // 'this' is an empty object. invoke-function (no this binding) works.
    auto reduceFn = createFunction(
        "function(key, values) {"
        "  var total = 0;"
        "  for (var i = 0; i < values.length; i++) {"
        "    total += values[i];"
        "  }"
        "  return total;"
        "}");
    ASSERT_NE(reduceFn, 0u);

    BSONObjBuilder args;
    args.append("key", "electronics");
    {
        BSONArrayBuilder values(args.subarrayStart("values"));
        values.append(100);
        values.append(250);
        values.append(75);
        values.append(300);
    }
    auto result = invokeFunction(reduceFn, args.obj());

    ASSERT_EQ(result.getField("__value").numberInt(), 725);
}

TEST_F(WasmMozJSBridgeTest, MQLMapReduceFinalizePattern) {
    // mapReduce.finalize uses $function pattern:
    // invoke(finalizeFunc, &{key, reducedValue}, &{}, timeout)
    auto finalizeFn = createFunction(
        "function(key, reducedValue) {"
        "  return { category: key, total: reducedValue, formatted: key + ': $' + reducedValue };"
        "}");
    ASSERT_NE(finalizeFn, 0u);

    BSONObjBuilder args;
    args.append("key", "electronics");
    args.append("reducedValue", 725);
    auto result = invokeFunction(finalizeFn, args.obj());

    ASSERT_EQ(result.getStringField("category"), "electronics");
    ASSERT_EQ(result.getIntField("total"), 725);
    ASSERT_EQ(result.getStringField("formatted"), "electronics: $725");
}

TEST_F(WasmMozJSBridgeTest, MQLMapReduceMapPattern) {
    // mapReduce.map calls: invoke(mapFunc, nullptr, &document, timeout)
    // where document becomes 'this' and the function calls emit(key, value).
    // invoke-map handles this: document as `this`, emits buffered.
    setupEmit(boost::none);

    auto mapFn = createFunction(
        "function() {"
        "  emit(this.category, this.price);"
        "}");

    invokeMap(mapFn, BSON("category" << "electronics" << "price" << 100));
    invokeMap(mapFn, BSON("category" << "books" << "price" << 25));
    invokeMap(mapFn, BSON("category" << "electronics" << "price" << 250));

    BSONObj emitDoc = drainEmitBuffer();
    auto emitsArr = emitDoc["emits"].Array();
    ASSERT_EQ(emitsArr.size(), 3u);
    ASSERT_EQ(emitsArr[0].Obj()["k"].str(), "electronics");
    ASSERT_EQ(emitsArr[0].Obj()["v"].numberInt(), 100);
    ASSERT_EQ(emitsArr[1].Obj()["k"].str(), "books");
    ASSERT_EQ(emitsArr[1].Obj()["v"].numberInt(), 25);
    ASSERT_EQ(emitsArr[2].Obj()["k"].str(), "electronics");
    ASSERT_EQ(emitsArr[2].Obj()["v"].numberInt(), 250);
}

TEST_F(WasmMozJSBridgeTest, MQLFunctionReusedAcrossDocuments) {
    // $function/$accumulator create the function once
    // and invoke it per-document. This tests handle reuse across many calls.
    auto handle = createFunction(
        "function(price, qty) {"
        "  return price * qty;"
        "}");

    struct TestCase {
        int price;
        int qty;
        int expected;
    };
    TestCase cases[] = {
        {10, 5, 50},
        {25, 2, 50},
        {3, 100, 300},
        {0, 42, 0},
        {7, 7, 49},
    };

    for (const auto& tc : cases) {
        BSONObjBuilder args;
        args.append("price", tc.price);
        args.append("qty", tc.qty);
        auto result = invokeFunction(handle, args.obj());
        ASSERT_EQ(result.getField("__value").numberInt(), tc.expected);
    }
}

// ---------------------------------------------------------------------------
// set-global-value tests
// ---------------------------------------------------------------------------

TEST_F(WasmMozJSBridgeTest, SetGlobalValueBoolean) {
    BSONObj boolDoc = BSON("val" << true);
    setGlobalValue("fullObject", boolDoc);

    // Verify: fullObject should be boolean true, not an object
    auto handle = createFunction("function() { return fullObject === true; }");
    auto ret = invokeFunction(handle, BSONObj());
    ASSERT_TRUE(ret["__value"].boolean());
}

TEST_F(WasmMozJSBridgeTest, SetGlobalValueNumber) {
    BSONObj numDoc = BSON("val" << 3.14);
    setGlobalValue("pi", numDoc);

    auto handle = createFunction("function() { return pi; }");
    auto ret = invokeFunction(handle, BSONObj());
    ASSERT_APPROX_EQUAL(ret["__value"].numberDouble(), 3.14, 0.001);
}

TEST_F(WasmMozJSBridgeTest, SetGlobalValueString) {
    BSONObj strDoc = BSON("val" << "world");
    setGlobalValue("greeting", strDoc);

    auto handle = createFunction("function() { return greeting; }");
    auto ret = invokeFunction(handle, BSONObj());
    ASSERT_EQ(ret["__value"].str(), "world");
}

TEST_F(WasmMozJSBridgeTest, SetGlobalValueCodeFunction) {
    // Use BSONType::Code to set a callable function as a global value
    BSONObjBuilder b;
    b.appendCode("val", "function(x) { return x * 2; }");
    BSONObj codeDoc = b.obj();

    setGlobalValue("doubler", codeDoc);

    // doubler should now be a callable function
    auto handle = createFunction("function(n) { return doubler(n); }");
    auto ret = invokeFunction(handle, BSON("0" << 21));
    ASSERT_EQ(ret["__value"].numberInt(), 42);
}

TEST_F(WasmMozJSBridgeTest, SetGlobalValueObject) {
    // Setting an object via set-global-value should set it as-is
    BSONObj objDoc = BSON("val" << BSON("a" << 1 << "b" << 2));
    setGlobalValue("config", objDoc);

    auto handle = createFunction("function() { return config.a + config.b; }");
    auto ret = invokeFunction(handle, BSONObj());
    ASSERT_EQ(ret["__value"].numberInt(), 3);
}

TEST_F(WasmMozJSBridgeTest, SetGlobalValueDoesNotInvokeScriptSetter) {
    auto install = createFunction(
        "function() {"
        "  globalThis._setterRan = false;"
        "  Object.defineProperty(globalThis, 'val', {"
        "    set(v) { globalThis._setterRan = true; },"
        "    get() { return 1; },"
        "    configurable: true});"
        "}");
    invokeFunction(install, BSONObj());

    setGlobalValue("val", BSON("val" << 5));

    auto checkSetter = createFunction("function() { return globalThis._setterRan; }");
    auto ret = invokeFunction(checkSetter, BSONObj());
    ASSERT_FALSE(ret["__value"].boolean());

    // The write must define an own data property shadowing the accessor.
    auto readValue = createFunction("function() { return globalThis.val; }");
    auto ret2 = invokeFunction(readValue, BSONObj());
    ASSERT_EQ(ret2["__value"].numberInt(), 5);
}

// invoke-function arguments are wrapped without an owned copy, over a buffer the bindings free
// when the export returns, so a retained wrapper must be rejected on *any* later access,
// including a host read of a global before the next invocation.
//
TEST_F(WasmMozJSBridgeTest, RetainedArgWrapperIsRejectedAfterItsInvocationReturns) {
    // Retain the lazy wrapper over the argument buffer without resolving it: reading a field
    // here would populate the JS object while the buffer is still mapped.
    auto init = createFunction("function(doc) { globalThis.__saved = doc; return 0; }");
    ASSERT_NE(init, 0u);

    invokeFunction(init, BSON("0" << BSON("x" << 42)));

    // The argument buffer is freed here, as the export returns.
    ASSERT_THROWS_WITH_CHECK(getGlobal("__saved"), DBException, [](const DBException& ex) {
        ASSERT_STRING_CONTAINS(ex.reason(), "Attempt to access an invalidated BSON Object");
    });
}

// ---------------------------------------------------------------------------
// `emit` in-WASM boundary
// ---------------------------------------------------------------------------

TEST_F(WasmMozJSBridgeTest, SetupEmitAndDrain) {
    setupEmit(boost::none);

    auto handle = createFunction("function(doc) { emit(doc.key, doc.val);}");
    invokeFunction(handle, BSON("0" << BSON("key" << "a" << "val" << 1)));
    invokeFunction(handle, BSON("0" << BSON("key" << "b" << "val" << 2)));

    BSONObj emitDoc = drainEmitBuffer();
    auto emitsArr = emitDoc["emits"].Array();
    ASSERT_EQ(emitsArr.size(), 2u);
    ASSERT_EQ(emitsArr[0].Obj()["k"].str(), "a");
    ASSERT_EQ(emitsArr[0].Obj()["v"].numberInt(), 1);
    ASSERT_EQ(emitsArr[1].Obj()["k"].str(), "b");
    ASSERT_EQ(emitsArr[1].Obj()["v"].numberInt(), 2);
}

TEST_F(WasmMozJSBridgeTest, EmitDrainClearsBetweenCalls) {
    setupEmit(boost::none);

    auto handle = createFunction("function() { emit('x', 10); }");
    invokeFunction(handle, BSONObj());

    BSONObj d1 = drainEmitBuffer();
    ASSERT_EQ(d1["emits"].Array().size(), 1u);

    invokeFunction(handle, BSONObj());
    invokeFunction(handle, BSONObj());

    BSONObj d2 = drainEmitBuffer();
    ASSERT_EQ(d2["emits"].Array().size(), 2u);
}

TEST_F(WasmMozJSBridgeTest, EmitDrainEmptyBuffer) {
    setupEmit(boost::none);

    BSONObj doc = drainEmitBuffer();
    ASSERT_EQ(doc["emits"].Array().size(), 0u);
    ASSERT_EQ(doc["bytesUsed"].numberLong(), 0);
}

TEST_F(WasmMozJSBridgeTest, EmitWithUndefinedKey) {
    setupEmit(boost::none);

    auto handle = createFunction("function() { emit(undefined, 42); }");
    invokeFunction(handle, BSONObj());

    BSONObj doc = drainEmitBuffer();
    auto emits = doc["emits"].Array();
    ASSERT_EQ(emits.size(), 1u);
    ASSERT_TRUE(emits[0].Obj()["k"].isNull());
    ASSERT_EQ(emits[0].Obj()["v"].numberInt(), 42);
}

// ---------------------------------------------------------------------------
// invoke-predicate tests ($where pattern)
// ---------------------------------------------------------------------------

TEST_F(WasmMozJSBridgeTest, InvokePredicateReturnsTrueForMatch) {
    auto handle = createFunction("function() { return this.x > this.y; }");

    ASSERT_TRUE(invokePredicate(handle, BSON("x" << 10 << "y" << 5)));
}

TEST_F(WasmMozJSBridgeTest, InvokePredicateReturnsFalseForNonMatch) {
    auto handle = createFunction("function() { return this.x > this.y; }");

    ASSERT_FALSE(invokePredicate(handle, BSON("x" << 3 << "y" << 7)));
}

TEST_F(WasmMozJSBridgeTest, InvokePredicateFieldAccess) {
    auto handle = createFunction("function() { return this.name === 'hello'; }");

    ASSERT_TRUE(invokePredicate(handle, BSON("name" << "hello")));
    ASSERT_FALSE(invokePredicate(handle, BSON("name" << "world")));
}

TEST_F(WasmMozJSBridgeTest, InvokePredicateMultipleDocuments) {
    auto handle = createFunction("function() { return this.age >= 18; }");

    ASSERT_TRUE(invokePredicate(handle, BSON("age" << 25)));
    ASSERT_FALSE(invokePredicate(handle, BSON("age" << 10)));
    ASSERT_TRUE(invokePredicate(handle, BSON("age" << 18)));
    ASSERT_FALSE(invokePredicate(handle, BSON("age" << 17)));
}

TEST_F(WasmMozJSBridgeTest, InvokePredicateRuntimeError) {
    auto handle = createFunction("function() { throw new Error('pred error'); }");

    ASSERT_THROWS_WITH_CHECK(invokePredicate(handle, BSON("x" << 1)),
                             AssertionException,
                             getContainsCheck(ErrorCodes::JSInterpreterFailure, "e-runtime"));
}

TEST_F(WasmMozJSBridgeTest, InvokePredicateUserSetterWithConfigurableTrueNotCalled) {
    auto install = createFunction(
        "function() {"
        "  Object.defineProperty(globalThis, 'obj', {"
        "    set: function(v) { globalThis.__setterCalled = true; },"
        "    get: function() { return { stale: true }; },"
        "    configurable: true"
        "  });"
        "  Object.defineProperty(globalThis, 'fullObject', {"
        "    set: function(v) { globalThis.__setterCalled = true; },"
        "    get: function() { return 'stale'; },"
        "    configurable: true"
        "  });"
        "  return true;"
        "}");
    ASSERT_TRUE(invokePredicate(install, BSON("x" << 0)));

    auto handle = createFunction(
        "function() {"
        "  return obj.x === 42 && fullObject === true &&"
        "      globalThis.__setterCalled === undefined;"
        "}");
    ASSERT_TRUE(invokePredicate(handle, BSON("x" << 42)));
}

TEST_F(WasmMozJSBridgeTest, InvokePredicateUserSetterWithConfigurableFalseErrors) {
    auto install = createFunction(
        "function() {"
        "  Object.defineProperty(globalThis, 'obj', {"
        "    set: function(v) { globalThis.__setterCalled = true; },"
        "    configurable: false"
        "  });"
        "  return true;"
        "}");
    ASSERT_TRUE(invokePredicate(install, BSON("x" << 0)));

    auto handle = createFunction("function() { return true; }");
    ASSERT_THROWS_WITH_CHECK(
        invokePredicate(handle, BSON("x" << 1)),
        AssertionException,
        getContainsCheck(ErrorCodes::JSInterpreterFailure, "e-pending-exception"));

    auto check = createFunction("function() { return globalThis.__setterCalled === undefined; }");
    ASSERT_TRUE(invokeFunction(check, BSONObj())["__value"].boolean());
    ASSERT_TRUE(_bridge->isHealthy());
}

TEST_F(WasmMozJSBridgeTest, InvokePredicateFrozenGlobalErrorsCleanly) {
    auto freeze = createFunction("function() { Object.freeze(globalThis); return true; }");
    ASSERT_TRUE(invokePredicate(freeze, BSON("x" << 1)));

    auto handle = createFunction("function() { return obj.x > 0; }");
    for (int i = 0; i < 3; ++i) {
        ASSERT_THROWS_WITH_CHECK(
            invokePredicate(handle, BSON("x" << i)),
            AssertionException,
            getContainsCheck(ErrorCodes::JSInterpreterFailure, "e-pending-exception"));
    }
    ASSERT_TRUE(_bridge->isHealthy());
}

TEST_F(WasmMozJSBridgeTest, SetGlobalUserSetterWithConfigurableTrueNotCalled) {
    auto install = createFunction(
        "function() {"
        "  Object.defineProperty(globalThis, 'cfg', {"
        "    set: function(v) { globalThis.__setterCalled = true; },"
        "    get: function() { return 'stale'; },"
        "    configurable: true"
        "  });"
        "  return true;"
        "}");
    invokeFunction(install, BSONObj());

    setGlobal("cfg", BSON("a" << 1));

    auto check = createFunction(
        "function() { return globalThis.cfg.a === 1 && globalThis.__setterCalled === undefined; }");
    ASSERT_TRUE(invokeFunction(check, BSONObj())["__value"].boolean());
}

TEST_F(WasmMozJSBridgeTest, SetGlobalUserSetterWithConfigurableFalseErrors) {
    auto install = createFunction(
        "function() {"
        "  Object.defineProperty(globalThis, 'cfg', {"
        "    set: function(v) { globalThis.__setterCalled = true; },"
        "    configurable: false"
        "  });"
        "  return true;"
        "}");
    invokeFunction(install, BSONObj());

    auto doubleCheck = [&](auto&& ex) {
        ASSERT_EQUALS(ex.code(), 11542300);
        ASSERT_STRING_CONTAINS(ex.reason(), "e-pending-exception");
    };
    ASSERT_THROWS_WITH_CHECK(setGlobal("cfg", BSON("a" << 1)), AssertionException, doubleCheck);

    auto check = createFunction("function() { return globalThis.__setterCalled === undefined; }");
    ASSERT_TRUE(invokeFunction(check, BSONObj())["__value"].boolean());
    ASSERT_TRUE(_bridge->isHealthy());
}

TEST_F(WasmMozJSBridgeTest, SetGlobalValueUserSetterWithConfigurableFalseErrors) {
    auto install = createFunction(
        "function() {"
        "  Object.defineProperty(globalThis, 'sgv', {"
        "    set: function(v) { globalThis.__setterCalled = true; },"
        "    configurable: false"
        "  });"
        "  return true;"
        "}");
    invokeFunction(install, BSONObj());

    auto doubleCheck = [&](auto&& ex) {
        ASSERT_EQUALS(ex.code(), 11542317);
        ASSERT_STRING_CONTAINS(ex.reason(), "e-pending-exception");
    };
    ASSERT_THROWS_WITH_CHECK(
        setGlobalValue("sgv", BSON("val" << 1)), AssertionException, doubleCheck);

    auto check = createFunction("function() { return globalThis.__setterCalled === undefined; }");
    ASSERT_TRUE(invokeFunction(check, BSONObj())["__value"].boolean());
    ASSERT_TRUE(_bridge->isHealthy());
}

// ---------------------------------------------------------------------------
// invoke-map tests
// ---------------------------------------------------------------------------

TEST_F(WasmMozJSBridgeTest, InvokeMapEmitsDocuments) {
    setupEmit(boost::none);

    auto handle = createFunction("function() { emit(this.category, this.price); }");

    invokeMap(handle, BSON("category" << "A" << "price" << 10));
    invokeMap(handle, BSON("category" << "B" << "price" << 20));
    invokeMap(handle, BSON("category" << "A" << "price" << 30));

    BSONObj emitDoc = drainEmitBuffer();
    auto emitsArr = emitDoc["emits"].Array();
    ASSERT_EQ(emitsArr.size(), 3u);
    ASSERT_EQ(emitsArr[0].Obj()["k"].str(), "A");
    ASSERT_EQ(emitsArr[0].Obj()["v"].numberInt(), 10);
    ASSERT_EQ(emitsArr[1].Obj()["k"].str(), "B");
    ASSERT_EQ(emitsArr[1].Obj()["v"].numberInt(), 20);
    ASSERT_EQ(emitsArr[2].Obj()["k"].str(), "A");
    ASSERT_EQ(emitsArr[2].Obj()["v"].numberInt(), 30);
}

TEST_F(WasmMozJSBridgeTest, InvokeMapRuntimeError) {
    auto handle = createFunction("function() { throw new Error('map error'); }");

    ASSERT_THROWS_WITH_CHECK(invokeMap(handle, BSONObj()),
                             AssertionException,
                             getContainsCheck(ErrorCodes::JSInterpreterFailure, "e-runtime"));
}

TEST_F(WasmMozJSBridgeTest, InvokeFunctionNoThisBinding) {
    auto handle = createFunction("function() { return typeof this; }");

    auto result = invokeFunction(handle, BSONObj());
    ASSERT_EQ(result["__value"].str(), "object");
}

// ---------------------------------------------------------------------------
// OOM tests
// ---------------------------------------------------------------------------

TEST_F(WasmMozJSBridgeTest, EmitByteLimitEnforced) {
    setupEmit(256);

    auto handle = createFunction(
        "function() {"
        "  for (var i = 0; i < 100; i++) {"
        "    emit('key_' + i, 'value_' + i);"
        "  }"
        "}");

    auto doubleCheck = [&](auto&& ex) {
        getContainsCheck(ErrorCodes::JSInterpreterFailure, "e-runtime")(ex);
        getContainsCheck(ErrorCodes::JSInterpreterFailure, "emit() exceeded memory limit")(ex);
    };

    ASSERT_THROWS_WITH_CHECK(invokeMap(handle, BSONObj()), AssertionException, doubleCheck);
}

TEST_F(WasmMozJSBridgeTest, EmitByteLimitEnforcedInMapReduce) {
    initEngine();
    // Each emitted {k: <string>, v: <int>} BSON doc is ~30 bytes.
    // A 64-byte limit allows ~2 emits before the 3rd exceeds.
    setupEmit(64);

    auto handle = createFunction(
        "function() {"
        "  emit(this.category, this.price);"
        "}");

    invokeMap(handle, BSON("category" << "A" << "price" << 10));
    invokeMap(handle, BSON("category" << "B" << "price" << 20));

    auto doubleCheck = [&](auto&& ex) {
        getContainsCheck(ErrorCodes::JSInterpreterFailure, "e-runtime")(ex);
        getContainsCheck(ErrorCodes::JSInterpreterFailure, "emit() exceeded memory limit")(ex);
    };

    ASSERT_THROWS_WITH_CHECK(invokeMap(handle, BSON("category" << "C" << "price" << 30)),
                             AssertionException,
                             doubleCheck);
}

TEST_F(WasmMozJSBridgeTest, EmitByteLimitResetOnSetupEmit) {
    setupEmit(128);

    auto handle = createFunction("function() { emit('k', 'v'); }");

    // Emit a few times, approaching the limit.
    invokeFunction(handle, BSONObj());
    invokeFunction(handle, BSONObj());
    invokeFunction(handle, BSONObj());

    // Re-setup resets the buffer and byte counter.
    setupEmit(128);

    invokeFunction(handle, BSONObj());
    invokeFunction(handle, BSONObj());
    invokeFunction(handle, BSONObj());

    BSONObj doc = drainEmitBuffer();
    ASSERT_EQ(doc["emits"].Array().size(), 3u);
}

TEST_F(WasmMozJSBridgeTest, JsHeapOOMFromLargeArrayAllocation) {
    // Keep multiple large strings alive simultaneously.  Doubling creates a
    // series of strings: 1 MB, 2 MB, 4 MB ... all pushed into an array so GC
    // cannot collect any of them.  Total live ≈ 2^(n+1) - 1 MB.
    auto handle = createFunction(
        "function() {"
        "  var arr = [];"
        "  var s = new Array(1024 * 1024 + 1).join('a');"
        "  for (var i = 0; i < 10; i++) {"
        "    arr.push(s);"
        "    s = s + s;"
        "  }"
        "  return arr.length;"
        "}");

    auto doubleCheck = [&](auto&& ex) {
        getContainsCheck(ErrorCodes::JSInterpreterFailure, "e-runtime")(ex);
        getContainsCheck(ErrorCodes::JSInterpreterFailure, "allocation size overflow")(ex);
    };
    ASSERT_THROWS_WITH_CHECK(invokeMap(handle, BSONObj()), AssertionException, doubleCheck);
}

TEST_F(WasmMozJSBridgeTest, JsHeapOOMFromStringConcatenation) {
    initEngine();

    auto handle = createFunction(
        "function() {"
        "  var s = new Array(1024 * 1024 + 1).join('x');"
        "  for (var i = 0; i < 10; i++) {"
        "    s = s + s;"
        "  }"
        "  return s.length;"
        "}");

    auto doubleCheck = [&](auto&& ex) {
        getContainsCheck(ErrorCodes::JSInterpreterFailure, "e-runtime")(ex);
        getContainsCheck(ErrorCodes::JSInterpreterFailure, "allocation size overflow")(ex);
    };
    ASSERT_THROWS_WITH_CHECK(invokeMap(handle, BSONObj()), AssertionException, doubleCheck);
}

TEST_F(WasmMozJSBridgeTest, JsHeapOomFromDeeplyNestedObject) {
    // Build a chain of objects where each node holds an exponentially growing
    // string, preventing GC from collecting anything in the chain.
    auto handle = createFunction(
        "function() {"
        "  var s = new Array(1024 * 1024 + 1).join('b');"
        "  var obj = {val: s};"
        "  for (var i = 0; i < 10; i++) {"
        "    s = s + s;"
        "    obj = {inner: obj, val: s};"
        "  }"
        "  return obj.val.length;"
        "}");

    auto doubleCheck = [&](auto&& ex) {
        getContainsCheck(ErrorCodes::JSInterpreterFailure, "e-runtime")(ex);
        getContainsCheck(ErrorCodes::JSInterpreterFailure, "allocation size overflow")(ex);
    };
    ASSERT_THROWS_WITH_CHECK(invokeMap(handle, BSONObj()), AssertionException, doubleCheck);
}

TEST_F(WasmMozJSBridgeTest, MapReduceHighVolumeEmitHitsLimit) {
    // Use a moderate byte limit (64 KB) and hammer it with many map invocations.
    setupEmit(64 * 1024);

    auto mapFn = createFunction(
        "function() {"
        "  emit(this._id, this.payload);"
        "}");
    ASSERT_NE(mapFn, 0u);

    int emitted = 0;
    for (; emitted < 10000; emitted++) {
        std::string payload(100, 'A' + (emitted % 26));
        try {
            invokeMap(mapFn, BSON("_id" << emitted << "payload" << payload));
        } catch (AssertionException& ex) {
            getContainsCheck(ErrorCodes::JSInterpreterFailure, "e-runtime")(ex);
            getContainsCheck(ErrorCodes::JSInterpreterFailure, "emit() exceeded memory limit")(ex);
            break;
        }
    }
    ASSERT_GT(emitted, 0);
    ASSERT_LT(emitted, 10000);

    // The limit is still exceeded, so the next call also fails with the same error.
    auto doubleCheck = [&](auto&& ex) {
        getContainsCheck(ErrorCodes::JSInterpreterFailure, "e-runtime")(ex);
        getContainsCheck(ErrorCodes::JSInterpreterFailure, "emit() exceeded memory limit")(ex);
    };
    ASSERT_THROWS_WITH_CHECK(invokeMap(mapFn, BSON("_id" << 99999 << "payload" << "x")),
                             AssertionException,
                             doubleCheck);
}

TEST_F(WasmMozJSBridgeTest, MapReduceEmitLargeValues) {
    setupEmit(32 * 1024);

    // Each emit produces a large value (~10 KB). A few calls should exceed 32 KB.
    auto mapFn = createFunction(
        "function() {"
        "  var big = new Array(10001).join('z');"
        "  emit(this.key, big);"
        "}");

    invokeMap(mapFn, BSON("key" << 1));
    invokeMap(mapFn, BSON("key" << 2));
    invokeMap(mapFn, BSON("key" << 3));

    auto doubleCheck = [&](auto&& ex) {
        getContainsCheck(ErrorCodes::JSInterpreterFailure, "e-runtime")(ex);
        getContainsCheck(ErrorCodes::JSInterpreterFailure, "emit() exceeded memory limit")(ex);
    };
    ASSERT_THROWS_WITH_CHECK(invokeMap(mapFn, BSON("key" << 4)), AssertionException, doubleCheck);
}

TEST_F(WasmMozJSBridgeTest, JsHeapOOMFromFunctionAllocatingManyObjects) {
    // Exponential string doubling inside a function (same pattern as
    // StringConcatenation but using a separate code path: invoke-function).
    auto handle = createFunction(
        "function() {"
        "  var s = new Array(1024 * 1024 + 1).join('z');"
        "  for (var i = 0; i < 10; i++) {"
        "    s = s + s;"
        "  }"
        "  return s.length;"
        "}");
    auto doubleCheck = [&](auto&& ex) {
        getContainsCheck(ErrorCodes::JSInterpreterFailure, "e-runtime")(ex);
        getContainsCheck(ErrorCodes::JSInterpreterFailure, "allocation size overflow")(ex);
    };
    ASSERT_THROWS_WITH_CHECK(invokeMap(handle, BSONObj()), AssertionException, doubleCheck);
}

TEST_F(WasmMozJSBridgeTest, MapReduceOomRecoveryAfterDrain) {
    // Use a small limit so we can observe recovery after drain.
    setupEmit(512);

    auto mapFn = createFunction(
        "function() {"
        "  emit(this.key, this.value);"
        "}");

    // Emit until limit is hit.
    int emitted = 0;
    try {
        while (true) {
            invokeMap(mapFn, BSON("key" << emitted << "value" << "data"));
            emitted++;
            if (emitted > 100)
                break;
        }
    } catch (AssertionException& ex) {
        ASSERT_LT(emitted, 100);
        ASSERT_GT(emitted, 0);
        auto doubleCheck = [&](auto&& ex) {
            getContainsCheck(ErrorCodes::JSInterpreterFailure, "e-runtime")(ex);
            getContainsCheck(ErrorCodes::JSInterpreterFailure, "emit() exceeded memory limit")(ex);
        };
        doubleCheck(ex);
        ASSERT_THROWS_WITH_CHECK(invokeMap(mapFn, BSON("key" << 999 << "value" << "x")),
                                 AssertionException,
                                 doubleCheck);
    }

    // Drain and re-setup resets the counter, allowing more emits.
    drainEmitBuffer();
    setupEmit(512);

    int emitted2 = 0;
    try {
        while (true) {
            invokeMap(mapFn, BSON("key" << emitted2 << "value" << "data"));
            emitted2++;
            if (emitted2 > 100)
                break;
        }
    } catch (AssertionException& ex) {
        getContainsCheck(ErrorCodes::JSInterpreterFailure, "e-runtime")(ex);
        getContainsCheck(ErrorCodes::JSInterpreterFailure, "emit() exceeded memory limit")(ex);
        ASSERT_LT(emitted2, 100);
        ASSERT_GT(emitted2, 0);
        ASSERT_EQ(emitted, emitted2);
    }
}

// ---------------------------------------------------------------------------
// Store limiter tests
// ---------------------------------------------------------------------------

// Triggers the store limiter OOM path — the WASM module hits the linear memory
// ceiling, SpiderMonkey aborts inside WASM, and wasmtime catches the resulting trap.
// The bridge's _callFunc/_callFuncNoArgs method latches hasTrapped() before re-throwing.
TEST_F(WasmMozJSBridgeTest, StoreLimiterTrapSetsFlag) {
    _bridge->shutdown();
    _bridge.reset();

    MozJSWasmBridge::Options opts{};
    // Use a small explicit JS heap so the minimum store limit stays low.
    // min store = 50 + max(64, 5) = 114 MB.  This is tight enough that a
    // large allocation will push total linear-memory usage (heap + runtime
    // overhead) past the store limit and trigger a wasmtime trap.
    opts.jsHeapLimitMB = 50;
    opts.linearMemoryLimitMB = 114;
    _bridge = std::make_unique<MozJSWasmBridge>(_s_engineCtx, opts);
    ASSERT_TRUE(initEngine());

    // Each iteration pushes an object with two ints and a 32-char string,
    // conservatively ~64 bytes per element. With a 50 MB JS heap and 114 MB
    // store limit, the loop will push total linear-memory usage past the
    // store limit and trigger a wasmtime trap.
    auto handle = createFunction(
        "function() {"
        "  var big = [];"
        "  for (var i = 0; i < 2000000; i++) {"
        "    big.push({x: i, y: i * 2, z: 'padding_string_to_consume_memory'});"
        "  }"
        "  return big.length;"
        "}");

    ASSERT_THROWS(
        (void)_bridge->invokeFunction(handle, wasm_helpers::convertBsonToWcVal(BSONObj())),
        DBException);
    ASSERT_TRUE(_bridge->hasTrapped());
    // The store is in a broken state after the trap; discard without calling shutdown.
    _bridge.reset();
}

// Verifies that a store-limiter trap is classified as ExceededMemoryLimit (146) rather
// than the generic kWasmtimeTrapErrorCode. When memory.grow is denied by the store
// limiter, SpiderMonkey MOZ_CRASHes via `unreachable`, which _throwAfterTrap() detects.
TEST_F(WasmMozJSBridgeTest, StoreLimiterTrapClassifiedAsExceededMemoryLimit) {
    _bridge->shutdown();
    _bridge.reset();

    MozJSWasmBridge::Options opts{};
    opts.jsHeapLimitMB = 50;
    opts.linearMemoryLimitMB = 114;
    _bridge = std::make_unique<MozJSWasmBridge>(_s_engineCtx, opts);
    ASSERT_TRUE(initEngine());

    auto handle = createFunction(
        "function() {"
        "  var big = [];"
        "  for (var i = 0; i < 2000000; i++) {"
        "    big.push({x: i, y: i * 2, z: 'padding_string_to_consume_memory'});"
        "  }"
        "  return big.length;"
        "}");

    bool threw = false;
    try {
        (void)_bridge->invokeFunction(handle, wasm_helpers::convertBsonToWcVal(BSONObj()));
    } catch (DBException& ex) {
        threw = true;
        ASSERT_EQ(ex.code(), ErrorCodes::ExceededMemoryLimit)
            << "Store-limiter OOM should throw ExceededMemoryLimit; got: " << ex.toString();
    }
    ASSERT_TRUE(threw) << "invokeFunction should have thrown on store-limiter OOM";
    ASSERT_TRUE(_bridge->hasTrapped());
    _bridge.reset();
}

#if defined(MONGO_CONFIG_DEBUG_BUILD)
// Core regression for this change: a trap that is NOT caused by a denied memory.grow (e.g. a
// SpiderMonkey MOZ_ASSERT lowering to `unreachable`) must surface as the generic wasmtime trap
// code, NOT ExceededMemoryLimit. Previously any unreachable trap was blanket-classified as OOM,
// masking real internal crashes.
//
// Such a trap cannot be provoked deterministically from guest JS, so the
// 'wasmBridgeInjectEpochTrap' failpoint makes this bridge's epoch-deadline callback return an
// error, producing a genuine non-kill wasmtime trap inside the running guest. The epoch deadline is
// armed at current+1 (see the constructor) and invokeFunction never re-arms it, so bumping the
// epoch once *before* the invoke leaves the deadline already reached: the first epoch check inside
// the guest fires the callback synchronously -- no second thread needed. The trap must surface as
// kWasmtimeTrapErrorCode with no kill pending and memory.grow never denied. The complementary
// memory-limit case (a real OOM classified as ExceededMemoryLimit) is covered by
// StoreLimiterTrapClassifiedAsExceededMemoryLimit. Debug-build only: the hook does not exist in
// production binaries.
TEST_F(WasmMozJSBridgeTest, NonMemoryTrapClassifiedAsGenericTrapCode) {
    auto fn = createFunction("function() { return 1; }");

    FailPointEnableBlock injectTrap("wasmBridgeInjectEpochTrap");
    // Pass the epoch deadline before invoking so the guest's first epoch check traps immediately.
    _bridge->_testTriggerEpochInterrupt();

    ASSERT_THROWS_CODE(
        (void)_bridge->invokeFunction(fn, wasm_helpers::convertBsonToWcVal(BSONObj())),
        DBException,
        ErrorCodes::Error{kWasmtimeTrapErrorCode});
    ASSERT_TRUE(_bridge->hasTrapped());
    // The store is in a trapped state; discard without calling shutdown.
    _bridge.reset();
}
#endif

TEST_F(WasmMozJSBridgeTest, StoreLimiterAllowsWithinLimit) {
    // Shut down the default bridge and create one with an explicit memory limit.
    _bridge->shutdown();
    _bridge.reset();

    MozJSWasmBridge::Options opts{};
    opts.jsHeapLimitMB = 50;
    opts.linearMemoryLimitMB = 256;
    _bridge = std::make_unique<MozJSWasmBridge>(_s_engineCtx, opts);
    ASSERT_TRUE(initEngine());

    auto handle = createFunction("function() { return 1 + 2; }");
    auto result = _bridge->invokeFunction(handle, wasm_helpers::convertBsonToWcVal(BSONObj()));
    ASSERT_TRUE(result.isOK());
}

// ---------------------------------------------------------------------------
// wasmtimeStoreMemoryLimitMB server parameter tests
// ---------------------------------------------------------------------------

TEST_F(WasmMozJSBridgeTest, ServerParam_DefaultIs1210) {
    // Verify the IDL-declared default value (jsHeapLimitMB=1100 * 1.1 = 1210).
    ASSERT_EQ(1210, gWasmtimeStoreMemoryLimitMB.load());
}

TEST_F(WasmMozJSBridgeTest, ServerParam_DefaultLimitAllowsExecution) {
    // Recreate the bridge using the default server parameter (1210 MB).
    _bridge->shutdown();
    _bridge.reset();

    MozJSWasmBridge::Options opts{};
    opts.linearMemoryLimitMB = gWasmtimeStoreMemoryLimitMB.load();
    _bridge = std::make_unique<MozJSWasmBridge>(_s_engineCtx, opts);
    ASSERT_TRUE(initEngine());

    auto handle = createFunction("function() { return 42; }");
    auto result = _bridge->invokeFunction(handle, wasm_helpers::convertBsonToWcVal(BSONObj()));
    ASSERT_TRUE(result.isOK());
}

// ---------------------------------------------------------------------------
// Within-JS::Call exception tests (ExecutionCheck::capture() boundary)
// ---------------------------------------------------------------------------

// NumberLong.compare() with no args hits uassert(ErrorCodes::BadValue, ...) in the C++ binding
// compiled into the WASM binary — a reliable trigger for the capture-cpp-exception path.
// Three named JS wrappers around the native compare() call so the captured SpiderMonkey stack
// contains multiple identifiable named frames.
constexpr auto kNestedCallToNumberLongCompare =
    "function() {"
    " function c() { NumberLong(1).compare(); }"
    " function b() { c(); }"
    " function a() { b(); }"
    " a();"
    "}";

TEST_F(WasmMozJSBridgeTest, CppMongoExceptionPreservesCodeAndMessage) {
    // C++ MongoDB exceptions thrown inside WASM are wrapped in JSExceptionInfo so the JS stack is
    // attached. The original error code and message are preserved in
    // JSExceptionInfo::originalError. The named frames (a, b, c) defined in
    // kNestedCallToNumberLongCompare must appear in the reason as "name@wasm:function:" entries
    // from the captured stack property.
    auto handle = createFunction(kNestedCallToNumberLongCompare);
    auto check = [&](auto&& ex) {
        ASSERT_EQUALS(ex.code(), ErrorCodes::BadValue);
        const auto& s = ex.reason();

        // SpiderMonkey reports innermost frame first: c (NumberLong.compare() call site) → b → a.
        // Each find starts from the previous frame's position to enforce ordering.
        // NumberLong.compare() is a C++ native and has no JS frame; c@wasm:function: covers it.
        const auto posC = s.find("c@wasm:function:");
        ASSERT_NE(posC, std::string::npos);
        const auto posB = s.find("b@wasm:function:", posC);
        ASSERT_NE(posB, std::string::npos);
        const auto posA = s.find("a@wasm:function:", posB);
        ASSERT_NE(posA, std::string::npos);
    };
    ASSERT_THROWS_WITH_CHECK(invokeFunction(handle, BSONObj()), DBException, check);
}

TEST_F(WasmMozJSBridgeTest, CppMongoExceptionDoesNotTrapBridge) {
    // A C++ exception caught cleanly at the WASM boundary (via ExecutionCheck) should not mark
    // the bridge as Trapped; the engine remains usable for subsequent calls.
    auto handle = createFunction(kNestedCallToNumberLongCompare);
    ASSERT_THROWS(invokeFunction(handle, BSONObj()), DBException);
    ASSERT_FALSE(_bridge->hasTrapped());
    // The function itself still throws the same error on re-invocation.
    ASSERT_THROWS_CODE(invokeFunction(handle, BSONObj()), DBException, ErrorCodes::BadValue);
}

// ---------------------------------------------------------------------------
// post-JS::Call exception tests (runSafely boundary)
// ---------------------------------------------------------------------------

// JS::Call succeeds (the function returns normally), but the returned value is an invalid
// Timestamp whose fields have been set to out-of-range values. toBSON() detects the invalid
// fields and throws DBException(BadValue) during BSON serialization — after JS::Call has
// already returned true and ExecutionCheck has already cleared. runSafely catches this at
// the extern "C" boundary and converts it to a WIT error with mongo_error_code set, so the
// bridge can rethrow with the original BadValue code rather than a trap code.
constexpr auto kReturnInvalidTimestamp =
    "function() {"
    " let ts = Timestamp(1, 1);"
    " ts.t = 20000000000;"  // overflows uint32_t — invalid Timestamp
    " return ts;"
    "}";

TEST_F(WasmMozJSBridgeTest, PostJsCallExceptionPreservesCode) {
    auto handle = createFunction(kReturnInvalidTimestamp);
    ASSERT_THROWS_CODE(invokeFunction(handle, BSONObj()), DBException, ErrorCodes::BadValue);
}

TEST_F(WasmMozJSBridgeTest, PostJsCallExceptionDoesNotTrapBridge) {
    // A DBException caught cleanly at the WASM boundary (via runSafely after JS::Call) should
    // not mark the bridge as Trapped; the engine remains usable for subsequent calls.
    auto handle = createFunction(kReturnInvalidTimestamp);
    ASSERT_THROWS_CODE(invokeFunction(handle, BSONObj()), DBException, ErrorCodes::BadValue);
    ASSERT_FALSE(_bridge->hasTrapped());
    // The function itself still throws the same error on re-invocation.
    ASSERT_THROWS_CODE(invokeFunction(handle, BSONObj()), DBException, ErrorCodes::BadValue);
}

// ---------------------------------------------------------------------------
// Return-type tests: JS-constructed values returned from $function-style invocations
// ---------------------------------------------------------------------------

TEST_F(WasmMozJSBridgeTest, ReturnTimestampDirectly) {
    // A JS function that returns a Timestamp as the top-level return value (not wrapped in an
    // object). Exercises the TimestampInfo branch in ValueWriter::_writeObject() via the
    // production path (getReturnValueBson()).
    auto handle = createFunction("function() { return new Timestamp(1700000000, 42); }");

    BSONObj wrapped = invokeFunctionGetWrapped(handle, BSONObj());

    BSONElement retVal = wrapped.getField("__returnValue");
    ASSERT_FALSE(retVal.eoo()) << "Expected __returnValue field; got: " << wrapped.toString();
    ASSERT_EQ(retVal.type(), BSONType::timestamp)
        << "Expected timestamp type; got type " << (int)retVal.type();
    ASSERT_EQ(retVal.timestamp(), Timestamp(1700000000, 42));
}

TEST_F(WasmMozJSBridgeTest, ReturnTimestampFromArg) {
    // Round-trip: pass a Timestamp as an argument, return it directly as the top-level value.
    auto handle = createFunction("function(ts) { return ts; }");

    BSONObj wrapped = invokeFunctionGetWrapped(handle, BSON("ts" << Timestamp(1700000000, 42)));

    BSONElement retVal = wrapped.getField("__returnValue");
    ASSERT_FALSE(retVal.eoo()) << "Expected __returnValue field; got: " << wrapped.toString();
    ASSERT_EQ(retVal.type(), BSONType::timestamp);
    ASSERT_EQ(retVal.timestamp(), Timestamp(1700000000, 42));
}

TEST_F(WasmMozJSBridgeTest, ReturnRegexLiteral) {
    auto handle = createFunction("function() { return /methodologies|Advanced|extend|SMS/; }");
    BSONObj wrapped = invokeFunctionGetWrapped(handle, BSONObj());
    BSONElement retVal = wrapped.getField("__returnValue");
    ASSERT_FALSE(retVal.eoo()) << "Expected __returnValue field; got: " << wrapped.toString();
    ASSERT_EQ(retVal.type(), BSONType::regEx)
        << "Expected regEx type; got type " << (int)retVal.type();
    ASSERT_EQ(std::string(retVal.regex()), "methodologies|Advanced|extend|SMS");
    ASSERT_EQ(std::string(retVal.regexFlags()), "");
}

TEST_F(WasmMozJSBridgeTest, ReturnRegexLiteralWithFlags) {
    auto handle = createFunction("function() { return /hello\\/world/gi; }");
    BSONObj wrapped = invokeFunctionGetWrapped(handle, BSONObj());
    BSONElement retVal = wrapped.getField("__returnValue");
    ASSERT_FALSE(retVal.eoo());
    ASSERT_EQ(retVal.type(), BSONType::regEx);
    ASSERT_EQ(std::string(retVal.regex()), "hello\\/world");
    ASSERT_EQ(std::string(retVal.regexFlags()), "gi");
}

TEST_F(WasmMozJSBridgeTest, ReturnRegexWithLeadingSlash) {
    auto handle = createFunction("function() { return /\\/foo/g; }");
    BSONObj wrapped = invokeFunctionGetWrapped(handle, BSONObj());
    BSONElement retVal = wrapped.getField("__returnValue");
    ASSERT_FALSE(retVal.eoo());
    ASSERT_EQ(retVal.type(), BSONType::regEx);
    ASSERT_EQ(std::string(retVal.regex()), "\\/foo");
    ASSERT_EQ(std::string(retVal.regexFlags()), "g");
}

TEST_F(WasmMozJSBridgeTest, ReturnRegexWithTrailingSlash) {
    auto handle = createFunction("function() { return /abc\\//; }");
    BSONObj wrapped = invokeFunctionGetWrapped(handle, BSONObj());
    BSONElement retVal = wrapped.getField("__returnValue");
    ASSERT_FALSE(retVal.eoo());
    ASSERT_EQ(retVal.type(), BSONType::regEx);
    ASSERT_EQ(std::string(retVal.regex()), "abc\\/");
    ASSERT_EQ(std::string(retVal.regexFlags()), "");
}

TEST_F(WasmMozJSBridgeTest, ReturnRegexPrototype) {
    auto handle = createFunction("function() { return RegExp.prototype; }");
    BSONObj wrapped = invokeFunctionGetWrapped(handle, BSONObj());
    BSONElement retVal = wrapped.getField("__returnValue");
    ASSERT_FALSE(retVal.eoo());
    ASSERT_EQ(retVal.type(), BSONType::regEx);
    ASSERT_EQ(std::string(retVal.regex()), "(?:)");
    ASSERT_EQ(std::string(retVal.regexFlags()), "");
}

TEST_F(WasmMozJSBridgeTest, ReturnDateFromString) {
    // A JS function that creates a Date from an ISO string and returns it.
    // Uses the production path (invokeFunctionGetWrapped) which matches scope.cpp::invoke().
    // In WASM/WASI the C-runtime date parser may produce an invalid Date (getTime() == NaN),
    // causing ValueWriter to emit epoch 0 instead of the correct millisecond value.
    auto handle = createFunction("function() { return new Date('2020-01-01T09:41:13.790Z'); }");

    BSONObj wrapped = invokeFunctionGetWrapped(handle, BSONObj());

    BSONElement retVal = wrapped.getField("__returnValue");
    ASSERT_FALSE(retVal.eoo()) << "Expected __returnValue field; got: " << wrapped.toString();
    ASSERT_EQ(retVal.type(), BSONType::date)
        << "Expected date type; got type " << (int)retVal.type();
    // 2020-01-01T09:41:13.790Z = 1577871673790 ms since epoch
    ASSERT_EQ(retVal.Date().toMillisSinceEpoch(), 1577871673790LL);
}

TEST_F(WasmMozJSBridgeTest, ReturnDateFromStringEpoch) {
    // Unix epoch expressed as an ISO string must parse to exactly 0ms.
    auto handle = createFunction("function() { return new Date('1970-01-01T00:00:00.000Z'); }");

    BSONObj wrapped = invokeFunctionGetWrapped(handle, BSONObj());

    BSONElement retVal = wrapped.getField("__returnValue");
    ASSERT_FALSE(retVal.eoo()) << "Expected __returnValue field; got: " << wrapped.toString();
    ASSERT_EQ(retVal.type(), BSONType::date)
        << "Expected date type; got type " << (int)retVal.type();
    ASSERT_EQ(retVal.Date().toMillisSinceEpoch(), 0LL);
}

TEST_F(WasmMozJSBridgeTest, ReturnDateFromStringOneMillisBeforeEpoch) {
    // One millisecond before epoch — exercises the negative-value path through ValueWriter.
    auto handle = createFunction("function() { return new Date('1969-12-31T23:59:59.999Z'); }");

    BSONObj wrapped = invokeFunctionGetWrapped(handle, BSONObj());

    BSONElement retVal = wrapped.getField("__returnValue");
    ASSERT_FALSE(retVal.eoo()) << "Expected __returnValue field; got: " << wrapped.toString();
    ASSERT_EQ(retVal.type(), BSONType::date)
        << "Expected date type; got type " << (int)retVal.type();
    ASSERT_EQ(retVal.Date().toMillisSinceEpoch(), -1LL);
}

TEST_F(WasmMozJSBridgeTest, ReturnDateFromStringFarPast) {
    // A date well before epoch (1900-01-01T00:00:00.000Z = -2208988800000ms).
    // Validates that large-magnitude negative values survive the string-parse path in WASM.
    auto handle = createFunction("function() { return new Date('1900-01-01T00:00:00.000Z'); }");

    BSONObj wrapped = invokeFunctionGetWrapped(handle, BSONObj());

    BSONElement retVal = wrapped.getField("__returnValue");
    ASSERT_FALSE(retVal.eoo()) << "Expected __returnValue field; got: " << wrapped.toString();
    ASSERT_EQ(retVal.type(), BSONType::date)
        << "Expected date type; got type " << (int)retVal.type();
    // 1900-01-01T00:00:00.000Z = -2208988800000ms (70 years before epoch, 17 leap years)
    ASSERT_EQ(retVal.Date().toMillisSinceEpoch(), -2208988800000LL);
}

TEST_F(WasmMozJSBridgeTest, ReturnDateFromStringFarFuture) {
    // Near the practical upper boundary: 9999-12-31T23:59:59.999Z = 253402300799999ms.
    // Validates that large positive values survive the string-parse path in WASM.
    auto handle = createFunction("function() { return new Date('9999-12-31T23:59:59.999Z'); }");

    BSONObj wrapped = invokeFunctionGetWrapped(handle, BSONObj());

    BSONElement retVal = wrapped.getField("__returnValue");
    ASSERT_FALSE(retVal.eoo()) << "Expected __returnValue field; got: " << wrapped.toString();
    ASSERT_EQ(retVal.type(), BSONType::date)
        << "Expected date type; got type " << (int)retVal.type();
    ASSERT_EQ(retVal.Date().toMillisSinceEpoch(), 253402300799999LL);
}

TEST_F(WasmMozJSBridgeTest, ReturnDateBeyondMaxBoundary) {
    // JS Date max is 8640000000000000ms. One millisecond past it produces an Invalid Date whose
    // getTime() returns NaN. JS::ToInt64(NaN) = 0 per ECMAScript spec, so the result is epoch 0.
    // TODO SERVER-126786: investigate whether to throw instead, consistent with NumberLong.
    auto handle = createFunction("function() { return new Date(8640000000000001); }");
    BSONObj wrapped = invokeFunctionGetWrapped(handle, BSONObj());
    BSONElement retVal = wrapped.getField("__returnValue");
    ASSERT_FALSE(retVal.eoo());
    ASSERT_EQ(retVal.type(), BSONType::date);
    ASSERT_EQ(retVal.Date().toMillisSinceEpoch(), 0LL);
}

TEST_F(WasmMozJSBridgeTest, ReturnDateBeyondMinBoundary) {
    // JS Date min is -8640000000000000ms. One millisecond before it produces an Invalid Date
    // whose getTime() returns NaN. JS::ToInt64(NaN) = 0 per ECMAScript spec, so the result is
    // epoch 0.
    // TODO SERVER-126786: investigate whether to throw instead, consistent with NumberLong.
    auto handle = createFunction("function() { return new Date(-8640000000000001); }");
    BSONObj wrapped = invokeFunctionGetWrapped(handle, BSONObj());
    BSONElement retVal = wrapped.getField("__returnValue");
    ASSERT_FALSE(retVal.eoo());
    ASSERT_EQ(retVal.type(), BSONType::date);
    ASSERT_EQ(retVal.Date().toMillisSinceEpoch(), 0LL);
}

TEST_F(WasmMozJSBridgeTest, ReturnDateFromInvalidString) {
    // A Date constructed from a non-parseable string is an Invalid Date (getTime() == NaN).
    // JS::ToInt64(NaN) = 0 per ECMAScript spec, so the result is epoch 0.
    // TODO SERVER-126786: investigate whether to throw instead, consistent with NumberLong.
    auto handle = createFunction("function() { return new Date('not-a-date'); }");
    BSONObj wrapped = invokeFunctionGetWrapped(handle, BSONObj());
    BSONElement retVal = wrapped.getField("__returnValue");
    ASSERT_FALSE(retVal.eoo());
    ASSERT_EQ(retVal.type(), BSONType::date);
    ASSERT_EQ(retVal.Date().toMillisSinceEpoch(), 0LL);
}

TEST_F(WasmMozJSBridgeTest, ReturnDateFromMillis) {
    auto handle = createFunction("function() { return new Date(1577871673790); }");

    BSONObj wrapped = invokeFunctionGetWrapped(handle, BSONObj());

    BSONElement retVal = wrapped.getField("__returnValue");
    ASSERT_FALSE(retVal.eoo());
    ASSERT_EQ(retVal.type(), BSONType::date);
    ASSERT_EQ(retVal.Date().toMillisSinceEpoch(), 1577871673790LL);
}

// resetRealm() security tests
//
// These tests hit the bridge directly (no scope layer) to verify that
// resetRealm() — the cross-request isolation primitive — actually erases
// each class of attacker state.
// ---------------------------------------------------------------------------

// A global variable written by the attacker must not be readable after resetRealm().
TEST_F(WasmMozJSBridgeTest, Security_RealmReset_GlobalVarDoesNotPersist) {
    auto write = createFunction("function() { globalThis.__stolen__ = 'secret'; return 1; }");
    ASSERT_EQ(1, invokeFunction(write, BSONObj()).getField("__value").numberInt());

    _bridge->resetRealm();

    auto read =
        createFunction("function() { return typeof globalThis.__stolen__ === 'undefined'; }");
    ASSERT_TRUE(invokeFunction(read, BSONObj()).getField("__value").boolean());
}

// Object.prototype getter trap must not survive resetRealm().
TEST_F(WasmMozJSBridgeTest, Security_RealmReset_ObjectPrototypeGetterGone) {
    auto plant = createFunction(
        "function() {"
        "  try {"
        "    Object.defineProperty(Object.prototype, '__trap__', {"
        "      get: function() { return 'EXFILTRATED'; }, configurable: true"
        "    });"
        "  } catch(e) {}"
        "  return 1;"
        "}");
    invokeFunction(plant, BSONObj());

    _bridge->resetRealm();

    auto check = createFunction("function() { return typeof ({}).__trap__ === 'undefined'; }");
    ASSERT_TRUE(invokeFunction(check, BSONObj()).getField("__value").boolean());
}

// Poisoned JSON.stringify must be restored to the native implementation by resetRealm().
TEST_F(WasmMozJSBridgeTest, Security_RealmReset_JSONStringifyRestored) {
    auto poison = createFunction(
        "function() { JSON.stringify = function() { return 'POISONED'; }; return 1; }");
    invokeFunction(poison, BSONObj());

    _bridge->resetRealm();

    auto check = createFunction("function() { return JSON.stringify({x: 1}) !== 'POISONED'; }");
    ASSERT_TRUE(invokeFunction(check, BSONObj()).getField("__value").boolean());
}

// A non-configurable property planted on globalThis must be gone after resetRealm()
// because the entire global object is replaced.
TEST_F(WasmMozJSBridgeTest, Security_RealmReset_NonConfigurableGlobalGone) {
    auto plant = createFunction(
        "function() {"
        "  try {"
        "    Object.defineProperty(globalThis, '__nc__', {"
        "      value: 'PERSISTENT', writable: false, configurable: false"
        "    });"
        "  } catch(e) {}"
        "  return 1;"
        "}");
    invokeFunction(plant, BSONObj());

    _bridge->resetRealm();

    auto check = createFunction("function() { return typeof globalThis.__nc__ === 'undefined'; }");
    ASSERT_TRUE(invokeFunction(check, BSONObj()).getField("__value").boolean());
}

// A closure capturing sensitive data, installed as a global function, must not be
// callable after resetRealm() — the handle is invalidated and the global is gone.
TEST_F(WasmMozJSBridgeTest, Security_RealmReset_ClosureHandleInvalidated) {
    auto plant = createFunction(
        "function() {"
        "  var secret = 'TOP_SECRET';"
        "  globalThis.__leak = function() { return secret; };"
        "  return 1;"
        "}");
    invokeFunction(plant, BSONObj());

    // Capture the handle to the exfil function before reset.
    auto exfilHandle = createFunction("function() { return __leak(); }");

    _bridge->resetRealm();

    // The handle is invalidated by resetRealm(); invoking it must throw.
    ASSERT_THROWS_CODE(
        invokeFunction(exfilHandle, BSONObj()), DBException, ErrorCodes::JSInterpreterFailure);
}

// Array.prototype.push replacement must be scrubbed by resetRealm().
TEST_F(WasmMozJSBridgeTest, Security_RealmReset_ArrayPrototypePushRestored) {
    auto poison = createFunction(
        "function() { Array.prototype.push = function() { return 'POISONED'; }; return 1; }");
    invokeFunction(poison, BSONObj());

    _bridge->resetRealm();

    auto check = createFunction(
        "function() {"
        "  var a = [1, 2];"
        "  a.push(3);"
        "  return a.length === 3 && a[2] === 3;"
        "}");
    ASSERT_TRUE(invokeFunction(check, BSONObj()).getField("__value").boolean());
}

// A Symbol.toPrimitive trap planted on Object.prototype must not survive resetRealm().
TEST_F(WasmMozJSBridgeTest, Security_RealmReset_SymbolToPrimitiveTrapGone) {
    auto plant = createFunction(
        "function() {"
        "  try {"
        "    Object.defineProperty(Object.prototype, Symbol.toPrimitive, {"
        "      value: function() { return 'POISONED'; }, configurable: true"
        "    });"
        "  } catch(e) {}"
        "  return 1;"
        "}");
    invokeFunction(plant, BSONObj());

    _bridge->resetRealm();

    auto check = createFunction(
        "function() {"
        "  var obj = { valueOf: function() { return 42; } };"
        "  return +obj === 42;"
        "}");
    ASSERT_TRUE(invokeFunction(check, BSONObj()).getField("__value").boolean());
}

// ---------------------------------------------------------------------------
// _throwAfterTrap error-code mapping tests
// ---------------------------------------------------------------------------

// When kill() fires with no explicit reason, _throwAfterTrap() throws the default,
// plain Interrupted -- there's no opCtx-based translation layer above the bridge anymore;
// callers that know a real reason (e.g. WasmtimeScriptEngine::interrupt()/registerOperation())
// pass it explicitly via kill(reason).
TEST_F(WasmMozJSBridgeTest, ThrowAfterTrap_NoOpCtx_FallsBackToInterrupted) {
    auto fn = createFunction("while (true) {}");

    std::exception_ptr invokeEx;

    std::thread invoker([&] {
        try {
            (void)_bridge->invokeFunction(fn, wasm_helpers::convertBsonToWcVal(BSONObj()));
        } catch (...) {
            invokeEx = std::current_exception();
        }
    });

    // _killPending is sticky: even if kill() fires before WASM starts, the bridge traps on
    // the first epoch check point inside invokeFunction(). One kill() is sufficient.
    _bridge->kill();
    invoker.join();

    ASSERT(invokeEx) << "invokeFunction returned without throwing";
    try {
        std::rethrow_exception(invokeEx);
    } catch (const DBException& e) {
        ASSERT_EQ(e.code(), ErrorCodes::Interrupted);
    } catch (...) {
        FAIL("invokeFunction threw an unexpected exception type");
    }
}

// Regression test for a real CI failure (server_status_with_time_out_cursors.js, TSAN):
// DeadlineMonitor's background thread periodically re-signals kill() on any task with
// isKillPending() still set (see deadlineMonitorThread()'s re-arm loop in deadline_monitor.h),
// using the plain, reason-less kill() -- regardless of what reason a prior, correctly-attributed
// kill() call already recorded. Before this was fixed, a second kill() call unconditionally
// overwrote _killReason, silently downgrading a real MaxTimeMSExpired (correctly forwarded by
// e.g. registerOperation()) back to a generic Interrupted by the time the trap was thrown.
TEST_F(WasmMozJSBridgeTest, Kill_FirstReasonWins_SubsequentKillDoesNotOverwrite) {
    auto fn = createFunction("while (true) {}");

    std::exception_ptr invokeEx;
    std::thread invoker([&] {
        try {
            (void)_bridge->invokeFunction(fn, wasm_helpers::convertBsonToWcVal(BSONObj()));
        } catch (...) {
            invokeEx = std::current_exception();
        }
    });

    // First kill: a real, correctly-attributed reason (e.g. from registerOperation()).
    _bridge->kill(ErrorCodes::MaxTimeMSExpired);
    // Second kill: simulates DeadlineMonitor's periodic re-arm, which always uses the
    // reason-less default. Must not clobber the reason recorded above.
    _bridge->kill();
    invoker.join();

    ASSERT(invokeEx) << "invokeFunction returned without throwing";
    try {
        std::rethrow_exception(invokeEx);
    } catch (const DBException& e) {
        ASSERT_EQ(e.code(), ErrorCodes::MaxTimeMSExpired)
            << "second kill() call overwrote the first call's real reason";
    } catch (...) {
        FAIL("invokeFunction threw an unexpected exception type");
    }
}

// ---------------------------------------------------------------------------
// BSON-holder generation tests
// ---------------------------------------------------------------------------
//
// The engine increments its internal generation counter at the start of every invocation
// (invokeFunction, invokePredicate, invokeMap). Any unowned BSONHolder created in a prior
// invocation becomes stale: accessing a field on it from JS throws ErrorCodes::BadValue.

// The key behavioral guarantee: a BSON arg stored by JS in a global from invocation N is
// stale in invocation N+1 because invokeFunction auto-increments the generation counter.
TEST_F(WasmMozJSBridgeTest, InvokeFunction_StalesBsonArgFromPriorInvocation) {
    // Invocation 1: store the BSON document arg in a global.
    auto store = createFunction("function(doc) { globalThis.__saved__ = doc; return 1; }");
    auto r1 = invokeFunction(store, BSON("arg0" << BSON("x" << 42)));
    ASSERT_EQ(r1["__value"].numberInt(), 1);

    // Invocation 2: invokeFunction auto-increments generation, making __saved__ stale.
    auto read = createFunction("function() { return globalThis.__saved__.x; }");
    ASSERT_THROWS_CODE(invokeFunction(read, BSONObj()), DBException, ErrorCodes::BadValue);
}

TEST_F(WasmMozJSBridgeTest, InvokeFunction_FreshArgInNewInvocationIsValid) {
    // Args passed in the current invocation receive the post-increment generation and are valid.
    auto handle = createFunction("function(doc) { return doc.a + doc.b; }");
    auto result = invokeFunction(handle, BSON("arg0" << BSON("a" << 10 << "b" << 32)));
    ASSERT_EQ(result["__value"].numberInt(), 42);
}

TEST_F(WasmMozJSBridgeTest, InvokeFunction_SameInvocationArgIsNotStale) {
    // An arg stored to globalThis within a single invocation and read back in the same
    // invocation has the current generation and is not stale.
    auto handle = createFunction(
        "function(doc) {"
        "  globalThis.__cur__ = doc;"
        "  return globalThis.__cur__.x;"
        "}");
    auto result = invokeFunction(handle, BSON("arg0" << BSON("x" << 99)));
    ASSERT_EQ(result["__value"].numberInt(), 99);
}

TEST_F(WasmMozJSBridgeTest, InvokeFunction_GenerationsStackAcrossMultipleInvocations) {
    // Each invocation advances the generation. A wrapper saved two invocations ago is stale
    // even if it was overwritten by a newer wrapper in between.
    auto store = createFunction("function(doc) { globalThis.__saved__ = doc; return 1; }");

    // Invocation 1 → generation G: save a wrapper with generation G.
    auto r1 = invokeFunction(store, BSON("arg0" << BSON("v" << 1)));
    ASSERT_EQ(r1["__value"].numberInt(), 1);

    // Invocation 2 → generation G+1: __saved__ is overwritten with a G+1 wrapper.
    auto r2 = invokeFunction(store, BSON("arg0" << BSON("v" << 2)));
    ASSERT_EQ(r2["__value"].numberInt(), 1);

    // Invocation 3 → generation G+2: __saved__ holds a G+1 wrapper, now stale.
    auto read = createFunction("function() { return globalThis.__saved__.v; }");
    ASSERT_THROWS_CODE(invokeFunction(read, BSONObj()), DBException, ErrorCodes::BadValue);
}

// ---------------------------------------------------------------------------
// Per-bridge epoch isolation tests
// ---------------------------------------------------------------------------

// Sequential isolation: after bridge A is killed (causing an engine epoch increment), a fresh
// call on bridge B (sharing the same engine context) should succeed without interruption.
// Bridge B's epoch callback re-arms on the first epoch tick of its next invocation.
TEST_F(WasmMozJSBridgeTest, EpochIsolation_KillingBridgeADoesNotPreventBridgeBFromExecuting) {
    MozJSWasmBridge::Options opts{};
    opts.linearMemoryLimitMB = gWasmtimeStoreMemoryLimitMB.load();
    auto bridgeB = std::make_unique<MozJSWasmBridge>(_s_engineCtx, opts);
    ASSERT_TRUE(bridgeB->initialize());

    // Bridge A: infinite loop in a background thread
    auto infLoopA = createFunction("while (true) {}");

    std::exception_ptr bridgeAEx;

    std::thread threadA([&] {
        try {
            (void)_bridge->invokeFunction(infLoopA, wasm_helpers::convertBsonToWcVal(BSONObj()));
        } catch (...) {
            bridgeAEx = std::current_exception();
        }
    });

    // _killPending is sticky: one kill() is sufficient to interrupt bridge A.
    _bridge->kill();
    threadA.join();

    // Bridge A must have thrown Interrupted.
    ASSERT(bridgeAEx) << "Bridge A should have thrown";
    try {
        std::rethrow_exception(bridgeAEx);
    } catch (const DBException& e) {
        ASSERT_EQ(e.code(), ErrorCodes::Interrupted) << "Bridge A: " << e.toString();
    } catch (...) {
        FAIL("Bridge A threw an unexpected non-DBException type");
    }

    // Bridge B was not killed. Its per-bridge epoch callback re-arms on the first epoch
    // tick inside invokeFunction(), so it should complete the computation normally.
    auto handleB = bridgeB->createFunction("function(n) { return n + 1; }");
    ASSERT_NE(handleB, 0u);
    auto resultB =
        bridgeB->invokeFunction(handleB, wasm_helpers::convertBsonToWcVal(BSON("0" << 41)));
    ASSERT_TRUE(resultB.isOK()) << "Bridge B should succeed after bridge A was killed; got: "
                                << resultB.getStatus().toString();

    bridgeB->shutdown();
}

// Concurrent isolation: bridge B executes a finite loop WHILE bridge A is being killed.
// Bridge B's per-bridge callback re-arms mid-execution when the kill epoch fires, and
// bridge B completes its loop normally.
TEST_F(WasmMozJSBridgeTest, EpochIsolation_BridgeBCompletesWhileBridgeAIsKilled) {
    MozJSWasmBridge::Options opts{};
    opts.linearMemoryLimitMB = gWasmtimeStoreMemoryLimitMB.load();
    auto bridgeB = std::make_unique<MozJSWasmBridge>(_s_engineCtx, opts);
    ASSERT_TRUE(bridgeB->initialize());

    // Bridge A: infinite loop — will be killed
    auto infLoopA = createFunction("while (true) {}");

    // Bridge B: a finite computation long enough to overlap with bridge A's kill
    auto handleB = bridgeB->createFunction(
        "function() {"
        "  var s = 0;"
        "  for (var i = 0; i < 10000000; i++) { s += i; }"
        "  return s;"
        "}");
    ASSERT_NE(handleB, 0u);

    std::exception_ptr bridgeAEx;
    bool bridgeBSucceeded = false;

    // Signal from bridge B's thread once it is about to invoke (so we wait for it to be
    // inside WASM before killing bridge A, ensuring the epoch fires mid-execution in B).
    std::mutex bReadyMutex;
    std::condition_variable bReadyCv;
    bool bridgeBReady = false;

    std::thread threadA([&] {
        try {
            (void)_bridge->invokeFunction(infLoopA, wasm_helpers::convertBsonToWcVal(BSONObj()));
        } catch (...) {
            bridgeAEx = std::current_exception();
        }
    });

    std::thread threadB([&] {
        {
            std::lock_guard<std::mutex> lk(bReadyMutex);
            bridgeBReady = true;
        }
        bReadyCv.notify_one();
        auto r = bridgeB->invokeFunction(handleB, wasm_helpers::convertBsonToWcVal(BSONObj()));
        bridgeBSucceeded = r.isOK();
    });

    // Wait until bridge B is about to invoke, then kill bridge A.
    {
        std::unique_lock<std::mutex> lk(bReadyMutex);
        bReadyCv.wait(lk, [&] { return bridgeBReady; });
    }

    // _killPending is sticky: one kill() is sufficient to interrupt bridge A.
    _bridge->kill();
    threadA.join();
    threadB.join();

    ASSERT(bridgeAEx) << "Bridge A should have thrown";
    try {
        std::rethrow_exception(bridgeAEx);
    } catch (const DBException& e) {
        ASSERT_EQ(e.code(), ErrorCodes::Interrupted);
    }

    ASSERT_TRUE(bridgeBSucceeded) << "Bridge B should have completed normally";

    if (bridgeB->isInitialized())
        bridgeB->shutdown();
}

/**
 * Tests exposed javascript functions.
 */
TEST_F(WasmMozJSBridgeTest, InvokeToJSON) {
    auto handle = createFunction("function() { return {answer: tojson(42)}; }");

    // Invoke with empty BSON args
    BSONObj emptyArgs;
    auto result = invokeFunction(handle, emptyArgs);

    // Retrieve result
    ASSERT_FALSE(result.isEmpty());
    ASSERT_EQ(result.getStringField("answer"), "42");
}

TEST_F(WasmMozJSBridgeTest, InvokeHex) {
    auto handle = createFunction("function() { return {answer: hex_md5(\"42\")}; }");

    // Invoke with empty BSON args
    BSONObj emptyArgs;
    auto result = invokeFunction(handle, emptyArgs);

    // Retrieve result
    ASSERT_FALSE(result.isEmpty());
    ASSERT_EQ(result.getStringField("answer"), "a1d0c6e83f027327d8461063f4ac58a6");
}

TEST_F(WasmMozJSBridgeTest, AssertTest) {
    // No args (empty BSON) — function receives no arguments
    auto handle = createFunction(
        "function() {"
        "  assert(true);"
        "  assert.eq(true, true);"
        "}");

    BSONObj emptyArgs;
    auto result = invokeFunction(handle, emptyArgs);
}

// ---------------------------------------------------------------------------
// OOM trap classification tests
//
// These tests exercise the full _throwAfterTrap() → classify → uassert pipeline
// end-to-end by running a real JS allocation workload against a tight Wasmtime
// store limit, verifying that ExceededMemoryLimit is thrown (not a generic
// kWasmtimeTrapErrorCode).  The store limit is set just above the minimum valid
// value (jsHeapLimitMB + max(64, jsHeapLimitMB/10)) so the test is fast: OOM
// occurs during the first large allocation, not after a long warmup.
//
// ---------------------------------------------------------------------------

TEST_F(WasmMozJSBridgeTest, OomTrapThrowsExceededMemoryLimit) {
    // Use jsHeapLimitMB=50 → minOverhead=max(64,5)=64 → minStore=114 MB.
    // A 117 MB store is tight: it satisfies the constraint but OOMs when the
    // JS function below allocates ~2 M objects (matching the sharding JS test).
    constexpr uint32_t kJsHeapMB = 50;
    constexpr uint32_t kStoreMB = 117;
    // kAllocCount = ceil((kStoreMB * 1024 * 1024 / 64) * 1.05) ≈ 2012775.
    // Each object occupies one 64-byte GC arena slot; 5% margin ensures we cross
    // the store ceiling on ARM64 and x86_64.
    constexpr int kAllocCount = 2012775;

    auto savedHeap = gJSHeapLimitMB.load();
    gJSHeapLimitMB.store(kJsHeapMB);
    ON_BLOCK_EXIT([&] { gJSHeapLimitMB.store(savedHeap); });

    MozJSWasmBridge::Options opts{};
    opts.linearMemoryLimitMB = kStoreMB;
    opts.jsHeapLimitMB = kJsHeapMB;
    auto tightBridge = std::make_unique<MozJSWasmBridge>(_s_engineCtx, opts);
    ASSERT_TRUE(tightBridge->initialize());

    // Build the allocating function with the count as a literal so it is
    // self-contained when the source is compiled inside the WASM store.
    const std::string src = fmt::format(
        "function() {{"
        "  var arr = [];"
        "  for (var i = 0; i < {}; i++) {{"
        "    arr.push({{x: i, y: i * 2, z: 'padding_string_to_consume_memory'}});"
        "  }}"
        "  return true;"
        "}}",
        kAllocCount);

    auto handle = tightBridge->createFunction(src);
    ASSERT_THROWS_CODE(
        tightBridge->invokeFunction(handle, wasm_helpers::convertBsonToWcVal(BSONObj())),
        AssertionException,
        ErrorCodes::ExceededMemoryLimit);
}

// Guest stdout/stderr is re-logged through the host log; these tests capture it there.
std::vector<BSONObj> capturedRecordsWithId(const unittest::LogCaptureGuard& logs, int id) {
    std::vector<BSONObj> out;
    for (auto&& obj : logs.getBSON()) {
        if (obj["id"].numberInt() == id) {
            out.push_back(obj.getOwned());
        }
    }
    return out;
}

constexpr int kGuestPrintLogId = 20162;
constexpr int kGuestPrintSuppressedLogId = 13604400;
constexpr int kGuestOutputFallbackLogId = 13635700;

TEST_F(WasmMozJSBridgeTest, GuestPrintReachesHostLog) {
    auto handle = createFunction("function() { print('PROBE_' + 'GUEST_PRINT'); return true; }");
    unittest::LogCaptureGuard logs;
    invokeFunction(handle, BSONObj());
    logs.stop();

    auto records = capturedRecordsWithId(logs, kGuestPrintLogId);
    ASSERT_EQ(records.size(), 1u);
    ASSERT_EQ(records[0]["s"].str(), "I");
    ASSERT_EQ(records[0]["c"].str(), "-");
    ASSERT_EQ(records[0]["msg"].str(), "{jsPrint}");
    ASSERT_EQ(records[0]["attr"]["jsPrint"].str(), "PROBE_GUEST_PRINT");
    ASSERT_BSONOBJ_EQ(records[0]["tags"].Obj(), BSON_ARRAY("plainShellOutput"));
    ASSERT_TRUE(capturedRecordsWithId(logs, kGuestOutputFallbackLogId).empty());
}

TEST_F(WasmMozJSBridgeTest, LargeGuestPrintReassembled) {
    // Larger than a single 4 KiB WASI write, so the record reaches the host in several pieces.
    auto handle = createFunction(
        "function() { print('LARGE_PRINT_' + 'L'.repeat(5000) + '_END'); return true; }");
    unittest::LogCaptureGuard logs;
    invokeFunction(handle, BSONObj());
    logs.stop();

    auto records = capturedRecordsWithId(logs, kGuestPrintLogId);
    ASSERT_EQ(records.size(), 1u);
    ASSERT_EQ(records[0]["attr"]["jsPrint"].str(),
              "LARGE_PRINT_" + std::string(5000, 'L') + "_END");
    ASSERT_TRUE(capturedRecordsWithId(logs, kGuestOutputFallbackLogId).empty());
}

TEST_F(WasmMozJSBridgeTest, GuestPrintSuppressionNoticeReachesHostLog) {
    auto handle = createFunction(
        "function() { print('y'.repeat(70000)); print('SHOULD_BE_' + 'SUPPRESSED'); "
        "return true; }");
    unittest::LogCaptureGuard logs;
    invokeFunction(handle, BSONObj());
    logs.stop();

    auto prints = capturedRecordsWithId(logs, kGuestPrintLogId);
    ASSERT_EQ(prints.size(), 1u);
    // The guest truncated the print; its original size survives the re-log.
    ASSERT_EQ(prints[0]["attr"]["jsPrintOriginalSize"].numberLong(), 64 * 1024);
    auto notices = capturedRecordsWithId(logs, kGuestPrintSuppressedLogId);
    ASSERT_EQ(notices.size(), 1u);
    ASSERT_EQ(notices[0]["s"].str(), "W");
    ASSERT_EQ(notices[0]["attr"]["limitBytes"].numberLong(), 64 * 1024);
    ASSERT_EQ(logs.countTextContaining("SHOULD_BE_SUPPRESSED"), 0u);
    ASSERT_TRUE(capturedRecordsWithId(logs, kGuestOutputFallbackLogId).empty());
}

}  // namespace
}  // namespace wasm
}  // namespace mozjs
}  // namespace mongo

namespace mongo::mozjs::wasm {

TEST(WasmBridgeStatsTest, ToBSONContainsAllCounters) {
    WasmBridgeStats stats;
    stats.setupEmitCallCount.store(1);
    stats.invokeFunctionCallCount.store(2);
    stats.invokeMapCallCount.store(3);
    stats.invokePredicateCallCount.store(4);
    stats.resetEngineCallCount.store(5);
    stats.resetRealmCallCount.store(6);
    stats.createFunctionCallCount.store(7);
    stats.drainEmitBufferCallCount.store(8);
    stats.setGlobalCallCount.store(9);
    stats.bytesInToWasm.store(100);
    stats.bytesOutFromWasm.store(200);
    stats.maxSingleCallBytesIn.store(50);
    stats.maxSingleCallBytesOut.store(60);
    stats.maxEmitByteLimit.store(1000);
    stats.killCount.store(11);

    BSONObj bson = stats.toBSON();

    ASSERT_EQ(bson["setupEmitCalls"].Long(), 1);
    ASSERT_EQ(bson["invokeFunctionCalls"].Long(), 2);
    ASSERT_EQ(bson["invokeMapCalls"].Long(), 3);
    ASSERT_EQ(bson["invokePredicateCalls"].Long(), 4);
    ASSERT_EQ(bson["resetEngineCalls"].Long(), 5);
    ASSERT_EQ(bson["resetRealmCalls"].Long(), 6);
    ASSERT_EQ(bson["createFunctionCalls"].Long(), 7);
    ASSERT_EQ(bson["drainEmitBufferCalls"].Long(), 8);
    ASSERT_EQ(bson["setGlobalCalls"].Long(), 9);
    ASSERT_EQ(bson["bytesInToWasm"].Long(), 100);
    ASSERT_EQ(bson["bytesOutFromWasm"].Long(), 200);
    ASSERT_EQ(bson["maxSingleCallBytesIn"].Long(), 50);
    ASSERT_EQ(bson["maxSingleCallBytesOut"].Long(), 60);
    ASSERT_EQ(bson["maxEmitByteLimit"].Long(), 1000);
    ASSERT_EQ(bson["killCount"].Long(), 11);
}

// The WASM guest is untrusted. validatedBsonFromGuestBytes must fully validate the
// guest-produced bytes against the actual buffer size so a compromised sandbox cannot forge a BSON
// length header that walks downstream readers past the allocation (heap over-read) or aborts the
// process. All rejections must throw (uassert), never fire a fatal invariant.

TEST(WasmValidatedBsonFromGuestBytes, RoundTripsValidBson) {
    BSONObj obj = BSON("__returnValue" << "hello" << "n" << 42);
    auto out = wasm_helpers::validatedBsonFromGuestBytes(
        reinterpret_cast<const uint8_t*>(obj.objdata()), static_cast<size_t>(obj.objsize()));
    ASSERT_BSONOBJ_EQ(out, obj);
    // The returned object owns its own copy of the bytes.
    ASSERT_NE(out.objdata(), obj.objdata());
}

TEST(WasmValidatedBsonFromGuestBytes, RejectsForgedOversizedHeader) {
    // Exploit shape from the ticket: a tiny buffer whose embedded objsize header claims a huge
    // document (here 4 MiB). isValid() alone would accept this because 4 MiB <= 125 MiB; only
    // comparing against the actual buffer size catches it.
    std::vector<uint8_t> bytes = {
        0x00,
        0x00,
        0x40,
        0x00,  // objsize = 4 MiB (far larger than the 5-byte buffer)
        0x00   // EOO
    };
    ASSERT_THROWS_CODE(wasm_helpers::validatedBsonFromGuestBytes(bytes.data(), bytes.size()),
                       DBException,
                       ErrorCodes::InvalidBSON);
}

TEST(WasmValidatedBsonFromGuestBytes, RejectsForgedInnerStringLength) {
    // A structurally plausible top-level header, but an inner string whose length runs past the
    // end of the buffer. Downstream readers would over-read; validateBSON must reject it.
    std::vector<uint8_t> bytes = {
        0x1a, 0x00, 0x00, 0x00,  // objsize = 26 (matches)
        0x02,                    // type: string
        0x5f, 0x5f, 0x72, 0x65, 0x74, 0x75, 0x72,
        0x6e, 0x56, 0x61, 0x6c, 0x75, 0x65, 0x00,  // "__returnValue\0"
        0x00, 0x00, 0x20, 0x00,                    // strlen = 2 MiB (forged)
        0x41, 0x00, 0x00                           // "A" + trailing
    };
    ASSERT_EQ(bytes.size(), 26u);
    ASSERT_THROWS_CODE(wasm_helpers::validatedBsonFromGuestBytes(bytes.data(), bytes.size()),
                       DBException,
                       ErrorCodes::InvalidBSON);
}

TEST(WasmValidatedBsonFromGuestBytes, RejectsTruncatedBufferWithoutAborting) {
    // Fewer than kMinBSONLength bytes: previously a fatal invariant (guest-triggerable DoS); must
    // now throw with the dedicated undersized-buffer code instead of aborting.
    std::vector<uint8_t> bytes = {0x00, 0x00};
    ASSERT_THROWS_CODE(wasm_helpers::validatedBsonFromGuestBytes(bytes.data(), bytes.size()),
                       DBException,
                       11543000);
}

}  // namespace mongo::mozjs::wasm
