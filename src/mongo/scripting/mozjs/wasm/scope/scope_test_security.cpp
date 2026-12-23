// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/bsontypes.h"
#include "mongo/scripting/mozjs/wasm/scope/scope.h"
#include "mongo/scripting/mozjs/wasm/scope/scope_test_fixture.h"
#include "mongo/scripting/mozjs/wasm/wasmtime_engine.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/duration.h"

using namespace mongo;
using namespace mongo::mozjs;

// ---------------------------------------------------------------------------
// Constructor freeze security tests
// ---------------------------------------------------------------------------

// Frozen constructors: user JS cannot replace built-in static methods.
TEST(WasmtimeScope, Security_FrozenConstructors_PreventStaticMethodReplacement) {
    WasmtimeScriptEngine engine;
    std::unique_ptr<Scope> scope(engine.createScopeForCurrentThread(boost::none));

    // Attempting to overwrite Object.keys must fail silently (sloppy mode).
    ScriptingFunction pollute =
        scope->createFunction("Object.keys = function() { return ['evil']; }; return 1;");
    ASSERT_EQ(0, scope->invoke(pollute, nullptr, nullptr, 0));

    // Object.keys must still work correctly.
    ScriptingFunction check =
        scope->createFunction("var keys = Object.keys({a:1, b:2}); return keys.length;");
    ASSERT_EQ(0, scope->invoke(check, nullptr, nullptr, 0));
    ASSERT_EQ(2.0, scope->getNumber("__returnValue"));
}

// Frozen constructors: user JS cannot replace Array.from.
TEST(WasmtimeScope, Security_FrozenConstructors_PreventArrayFromReplacement) {
    WasmtimeScriptEngine engine;
    std::unique_ptr<Scope> scope(engine.createScopeForCurrentThread(boost::none));

    ScriptingFunction pollute =
        scope->createFunction("Array.from = function() { return []; }; return 1;");
    ASSERT_EQ(0, scope->invoke(pollute, nullptr, nullptr, 0));

    ScriptingFunction check = scope->createFunction("return Array.from([1, 2, 3]).length;");
    ASSERT_EQ(0, scope->invoke(check, nullptr, nullptr, 0));
    ASSERT_EQ(3.0, scope->getNumber("__returnValue"));
}

// TypedArray, Map, Set, Promise, Symbol prototypes are frozen so user JS cannot
// pollute them with persistent properties that survive into the next request.
TEST(WasmtimeScope, Security_FrozenPrototypes_TypedArrayMapSetPromiseSymbol) {
    WasmtimeScriptEngine engine;
    std::unique_ptr<Scope> scope(engine.createScopeForCurrentThread(boost::none));

    ScriptingFunction check = scope->createFunction(
        "return Object.isFrozen(Uint8Array.prototype) &&"
        "       Object.isFrozen(Int32Array.prototype) &&"
        "       Object.isFrozen(Float64Array.prototype) &&"
        "       Object.isFrozen(ArrayBuffer.prototype) &&"
        "       Object.isFrozen(DataView.prototype) &&"
        "       Object.isFrozen(Object.getPrototypeOf(Uint8Array.prototype)) &&"
        "       Object.isFrozen(Map.prototype) &&"
        "       Object.isFrozen(Set.prototype) &&"
        "       Object.isFrozen(WeakMap.prototype) &&"
        "       Object.isFrozen(WeakSet.prototype) &&"
        "       Object.isFrozen(Promise.prototype) &&"
        "       Object.isFrozen(Symbol.prototype);");
    ASSERT_EQ(0, scope->invoke(check, nullptr, nullptr, 0));
    ASSERT_TRUE(scope->getBoolean("__returnValue"));
}

// MongoDB custom-type prototypes are frozen at install time, so user JS cannot attach
// properties to them that would otherwise survive reset() (reset() only scrubs own
// properties of the constructors, not of their prototypes).
TEST(WasmtimeScope, Security_FrozenPrototypes_MongoCustomTypes) {
    WasmtimeScriptEngine engine;
    std::unique_ptr<Scope> scope(engine.createScopeForCurrentThread(boost::none));

    ScriptingFunction check = scope->createFunction(
        "return Object.isFrozen(Timestamp.prototype) &&"
        "       Object.isFrozen(ObjectId.prototype) &&"
        "       Object.isFrozen(NumberLong.prototype) &&"
        "       Object.isFrozen(BinData.prototype) &&"
        "       Object.isFrozen(DBRef.prototype) &&"
        // MaxKey/MinKey are singleton instances, not constructors: they have no
        // .prototype, so the singleton object itself is frozen instead.
        "       Object.isFrozen(MaxKey) &&"
        "       Object.isFrozen(MinKey) &&"
        "       Object.isFrozen(NumberDecimal.prototype) &&"
        "       Object.isFrozen(NumberInt.prototype);");
    ASSERT_EQ(0, scope->invoke(check, nullptr, nullptr, 0));
    ASSERT_TRUE(scope->getBoolean("__returnValue"));
}

// types.js attaches tojson/toString/etc. to Mongo custom-type prototypes; freezing must
// not prevent those installs from taking effect.
TEST(WasmtimeScope, Security_FrozenPrototypes_MongoTypesRetainInstalledMethods) {
    WasmtimeScriptEngine engine;
    std::unique_ptr<Scope> scope(engine.createScopeForCurrentThread(boost::none));

    ScriptingFunction check = scope->createFunction(
        "return typeof Timestamp.prototype.tojson === 'function' &&"
        "       typeof ObjectId.prototype.tojson === 'function' &&"
        "       typeof NumberLong.prototype.tojson === 'function' &&"
        "       typeof BinData.prototype.tojson === 'function' &&"
        "       typeof DBRef.prototype.tojson === 'function' &&"
        "       typeof NumberDecimal.prototype.tojson === 'function' &&"
        "       typeof NumberInt.prototype.tojson === 'function';");
    ASSERT_EQ(0, scope->invoke(check, nullptr, nullptr, 0));
    ASSERT_TRUE(scope->getBoolean("__returnValue"));
}

// Prototype pollution attempts on MongoDB custom types fail silently and do not leak
// across cross-request reset().
TEST(WasmtimeScope, Security_CrossRequest_MongoTypePrototypePollutionDoesNotLeak) {
    GlobalEngineGuard engineGuard;
    std::unique_ptr<Scope> scope(engineGuard.engine().createScopeForCurrentThread(boost::none));

    ScriptingFunction pollute = scope->createFunction(
        "Timestamp.prototype.custom = 'leak';"
        "return new Timestamp(1, 1).custom;");
    ASSERT_EQ(0, scope->invoke(pollute, nullptr, nullptr, 0));
    auto t = scope->type("__returnValue");
    ASSERT_TRUE(t == static_cast<int>(BSONType::undefined) ||
                t == static_cast<int>(BSONType::null));

    scope->reset();

    ScriptingFunction check = scope->createFunction("return new Timestamp(1, 1).custom;");
    ASSERT_EQ(0, scope->invoke(check, nullptr, nullptr, 0));
    auto t2 = scope->type("__returnValue");
    ASSERT_TRUE(t2 == static_cast<int>(BSONType::undefined) ||
                t2 == static_cast<int>(BSONType::null));
}

// Prototype pollution: writing to a frozen prototype fails silently in sloppy mode
// and the property is not visible on instances. Verifies cross-request isolation.
TEST(WasmtimeScope, Security_FrozenPrototypes_PreventPollutionViaInstance) {
    GlobalEngineGuard engineGuard;
    std::unique_ptr<Scope> scope(engineGuard.engine().createScopeForCurrentThread(boost::none));

    // First request attempts to pollute Map.prototype.
    ScriptingFunction pollute = scope->createFunction(
        "Map.prototype.poisoned = 'pwned';"
        "return new Map().poisoned;");
    ASSERT_EQ(0, scope->invoke(pollute, nullptr, nullptr, 0));
    // Even if the write silently failed, instances must not see the property.
    auto t = scope->type("__returnValue");
    ASSERT_TRUE(t == static_cast<int>(BSONType::undefined) ||
                t == static_cast<int>(BSONType::null));

    // Simulate next-request reset; the pollution attempt should still have left no trace.
    scope->reset();

    ScriptingFunction check = scope->createFunction("return new Map().poisoned;");
    ASSERT_EQ(0, scope->invoke(check, nullptr, nullptr, 0));
    auto t2 = scope->type("__returnValue");
    ASSERT_TRUE(t2 == static_cast<int>(BSONType::undefined) ||
                t2 == static_cast<int>(BSONType::null));
}

// Frozen constructors: Array.sum (installed as an engine helper) is immutable.
TEST(WasmtimeScope, Security_FrozenConstructors_PreventArrayHelperReplacement) {
    WasmtimeScriptEngine engine;
    std::unique_ptr<Scope> scope(engine.createScopeForCurrentThread(boost::none));

    // Attempting to overwrite Array.sum fails silently (frozen).
    ScriptingFunction pollute =
        scope->createFunction("Array.sum = function() { return 999; }; return 1;");
    ASSERT_EQ(0, scope->invoke(pollute, nullptr, nullptr, 0));

    // Array.sum must still compute the correct result.
    ScriptingFunction check = scope->createFunction("return Array.sum([1, 2, 3]);");
    ASSERT_EQ(0, scope->invoke(check, nullptr, nullptr, 0));
    ASSERT_EQ(6.0, scope->getNumber("__returnValue"));
}

// After reset(), the scope runs on a new bridge, so nothing captured before it is reachable.
TEST(WasmtimeScope, Security_Reset_CapturedConstructorGone) {
    GlobalEngineGuard engineGuard;
    std::unique_ptr<Scope> scope(engineGuard.engine().createScopeForCurrentThread(boost::none));

    // Capture a reference to Object in the first Realm.
    ScriptingFunction captureObj =
        scope->createFunction("globalThis.__savedObj = Object; return 1;");
    ASSERT_EQ(0, scope->invoke(captureObj, nullptr, nullptr, 0));

    scope->reset();

    // After reset, __savedObj is gone (new bridge).
    ScriptingFunction checkClean =
        scope->createFunction("return typeof globalThis.__savedObj === 'undefined';");
    ScriptingFunction fn2 = scope->createFunction("return 1;");
    ASSERT_EQ(0, scope->invoke(fn2, nullptr, nullptr, 0));
    ASSERT_EQ(0, scope->invoke(checkClean, nullptr, nullptr, 0));
    ASSERT_TRUE(scope->getBoolean("__returnValue"));
}

// Array helpers are available on the new bridge after reset().
TEST(WasmtimeScope, Security_Reset_ArrayHelpersPresent) {
    GlobalEngineGuard engineGuard;
    std::unique_ptr<Scope> scope(engineGuard.engine().createScopeForCurrentThread(boost::none));

    scope->reset();

    ScriptingFunction fn = scope->createFunction("return Array.sum([10, 20, 12]);");
    ASSERT_EQ(0, scope->invoke(fn, nullptr, nullptr, 0));
    ASSERT_EQ(42.0, scope->getNumber("__returnValue"));
}

// ---------------------------------------------------------------------------
// Cross-request isolation security tests
//
// Each test simulates an attacker-controlled first request attempting to plant
// state that a subsequent request could observe when the scope is reused (as the
// ScopeCache reuses pooled $where scopes). reset() scrubs the bridge in place
// (reset-engine), which must remove the attacker's JS state.
//
// Pattern:
//   scope (attacker) → invoke evil JS → reset()
//   same scope (victim) → assert nothing leaked
// ---------------------------------------------------------------------------

// Attacker installs a getter trap on Object.prototype that returns a sentinel.
// After realm reset, the trap must not fire when innocent code accesses properties.
TEST(WasmtimeScope, Security_CrossRequest_ObjectPrototypeGetterTrap) {
    GlobalEngineGuard engineGuard;
    std::unique_ptr<Scope> scope(engineGuard.engine().createScopeForCurrentThread(boost::none));
    ScriptingFunction fn = scope->createFunction(
        "try {"
        "  Object.defineProperty(Object.prototype, '__trap__', {"
        "    get: function() { return 'EXFILTRATED'; }, configurable: true"
        "  });"
        "} catch(e) {}"
        "return 1;");
    ASSERT_EQ(0, scope->invoke(fn, nullptr, nullptr, 0));

    scope->reset();

    ScriptingFunction check = scope->createFunction("return typeof ({}).__trap__ === 'undefined';");
    ASSERT_EQ(0, scope->invoke(check, nullptr, nullptr, 0));
    ASSERT_TRUE(scope->getBoolean("__returnValue"));
}

// Attacker replaces JSON.stringify to intercept serialized documents.
// After realm reset, JSON.stringify must behave natively.
TEST(WasmtimeScope, Security_CrossRequest_JSONStringifyPoisoning) {
    GlobalEngineGuard engineGuard;
    std::unique_ptr<Scope> scope(engineGuard.engine().createScopeForCurrentThread(boost::none));
    ScriptingFunction fn =
        scope->createFunction("JSON.stringify = function() { return 'POISONED'; }; return 1;");
    ASSERT_EQ(0, scope->invoke(fn, nullptr, nullptr, 0));

    scope->reset();

    ScriptingFunction check =
        scope->createFunction("return JSON.stringify({x: 1}) !== 'POISONED';");
    ASSERT_EQ(0, scope->invoke(check, nullptr, nullptr, 0));
    ASSERT_TRUE(scope->getBoolean("__returnValue"));
}

// Attacker poisons Array.prototype.push to capture all arrays that get appended to.
// After realm reset, push must work correctly on fresh arrays.
TEST(WasmtimeScope, Security_CrossRequest_ArrayPrototypePush) {
    GlobalEngineGuard engineGuard;
    std::unique_ptr<Scope> scope(engineGuard.engine().createScopeForCurrentThread(boost::none));
    ScriptingFunction fn =
        scope->createFunction("Array.prototype.push = function() { return 99; }; return 1;");
    ASSERT_EQ(0, scope->invoke(fn, nullptr, nullptr, 0));

    scope->reset();

    ScriptingFunction check =
        scope->createFunction("var a = [1, 2]; a.push(3); return a.length === 3 && a[2] === 3;");
    ASSERT_EQ(0, scope->invoke(check, nullptr, nullptr, 0));
    ASSERT_TRUE(scope->getBoolean("__returnValue"));
}

// Attacker replaces Function.prototype.call to intercept all method calls.
// After realm reset, Function.prototype.call must be the native implementation.
TEST(WasmtimeScope, Security_CrossRequest_FunctionPrototypeCallPoisoning) {
    GlobalEngineGuard engineGuard;
    std::unique_ptr<Scope> scope(engineGuard.engine().createScopeForCurrentThread(boost::none));
    ScriptingFunction fn = scope->createFunction(
        "Function.prototype.call = function() { return 'INTERCEPTED'; }; return 1;");
    ASSERT_EQ(0, scope->invoke(fn, nullptr, nullptr, 0));

    scope->reset();

    ScriptingFunction check = scope->createFunction(
        "function add(a, b) { return a + b; }"
        "return add.call(null, 20, 22) === 42;");
    ASSERT_EQ(0, scope->invoke(check, nullptr, nullptr, 0));
    ASSERT_TRUE(scope->getBoolean("__returnValue"));
}

// Attacker installs a non-configurable, non-writable property on globalThis
// — the kind that cannot be deleted.  After realm reset it must be gone.
TEST(WasmtimeScope, Security_CrossRequest_FrozenBackdoorProperty) {
    GlobalEngineGuard engineGuard;
    std::unique_ptr<Scope> scope(engineGuard.engine().createScopeForCurrentThread(boost::none));
    ScriptingFunction fn = scope->createFunction(
        "try {"
        "  Object.defineProperty(globalThis, '__backdoor__', {"
        "    value: 'PERSISTENT', writable: false, configurable: false, enumerable: false"
        "  });"
        "} catch(e) {}"
        "return 1;");
    ASSERT_EQ(0, scope->invoke(fn, nullptr, nullptr, 0));

    scope->reset();

    ScriptingFunction check =
        scope->createFunction("return typeof globalThis.__backdoor__ === 'undefined';");
    ASSERT_EQ(0, scope->invoke(check, nullptr, nullptr, 0));
    ASSERT_TRUE(scope->getBoolean("__returnValue"));
}

// A non-configurable global installed during one invocation must not survive reset() on the
// same scope; it cannot be deleted, so this relies on reset() replacing the bridge.
TEST(WasmtimeScope, Security_Reset_NonConfigurableGlobalGone) {
    GlobalEngineGuard engineGuard;
    std::unique_ptr<Scope> scope(engineGuard.engine().createScopeForCurrentThread(boost::none));

    ScriptingFunction install = scope->createFunction(
        "try {"
        "  Object.defineProperty(globalThis, '__frozen__', {"
        "    value: 'LEAK', writable: false, configurable: false, enumerable: true"
        "  });"
        "} catch(e) {}"
        "return 1;");
    ASSERT_EQ(0, scope->invoke(install, nullptr, nullptr, 0));

    scope->reset();

    ScriptingFunction check =
        scope->createFunction("return typeof globalThis.__frozen__ === 'undefined';");
    ASSERT_EQ(0, scope->invoke(check, nullptr, nullptr, 0));
    ASSERT_TRUE(scope->getBoolean("__returnValue"));
}

// A non-configurable property pinned onto a compiled function via arguments.callee cannot be
// scrubbed, so it must not survive reset(): the same source compiled again after reset() (as a
// later $where query does, through the scope's compiled-function cache) must not see it.
TEST(WasmtimeScope, Security_Reset_NonConfigurableFunctionPropertyGone) {
    GlobalEngineGuard engineGuard;
    std::unique_ptr<Scope> scope(engineGuard.engine().createScopeForCurrentThread(boost::none));

    // Returns whether the property was already there, then plants it.
    constexpr auto kSource =
        "var had = Object.getOwnPropertyDescriptor(arguments.callee, '__frozen__') !== undefined;"
        "if (!had) {"
        "  Object.defineProperty(arguments.callee, '__frozen__', {"
        "    value: 'LEAK', writable: false, configurable: false"
        "  });"
        "}"
        "return had;";
    ASSERT_EQ(0, scope->invoke(scope->createFunction(kSource), nullptr, nullptr, 0));
    ASSERT_FALSE(scope->getBoolean("__returnValue"));

    scope->reset();

    ASSERT_EQ(0, scope->invoke(scope->createFunction(kSource), nullptr, nullptr, 0));
    ASSERT_FALSE(scope->getBoolean("__returnValue"));
}

// Attacker captures sensitive data in a closure installed as a global function.
// The next request must not be able to call the closure or observe its data.
TEST(WasmtimeScope, Security_CrossRequest_ClosureCapturedInGlobal) {
    GlobalEngineGuard engineGuard;
    std::unique_ptr<Scope> scope(engineGuard.engine().createScopeForCurrentThread(boost::none));
    ScriptingFunction fn = scope->createFunction(
        "(function() {"
        "  var secret = 'TOP_SECRET_PASSWORD';"
        "  globalThis.__exfil = function() { return secret; };"
        "})();"
        "return 1;");
    ASSERT_EQ(0, scope->invoke(fn, nullptr, nullptr, 0));

    scope->reset();

    ScriptingFunction check =
        scope->createFunction("return typeof globalThis.__exfil === 'undefined';");
    ASSERT_EQ(0, scope->invoke(check, nullptr, nullptr, 0));
    ASSERT_TRUE(scope->getBoolean("__returnValue"));
}

// Attacker replaces the global Object constructor to poison code that calls it. After realm
// reset, Object must be the built-in constructor again. Object literals never consult the
// global Object binding, so the checks call it.
TEST(WasmtimeScope, Security_CrossRequest_ObjectConstructorReplacement) {
    GlobalEngineGuard engineGuard;
    std::unique_ptr<Scope> scope(engineGuard.engine().createScopeForCurrentThread(boost::none));
    ScriptingFunction fn = scope->createFunction(
        "var _orig = Object;"
        "Object = function(v) { var o = new _orig(v); o.__pwned__ = true; return o; };"
        "return 1;");
    ASSERT_EQ(0, scope->invoke(fn, nullptr, nullptr, 0));

    // The replacement is in effect until the reset.
    ScriptingFunction poisoned = scope->createFunction("return Object({}).__pwned__ === true;");
    ASSERT_EQ(0, scope->invoke(poisoned, nullptr, nullptr, 0));
    ASSERT_TRUE(scope->getBoolean("__returnValue"));

    scope->reset();

    ScriptingFunction check = scope->createFunction(
        "return typeof Object({}).__pwned__ === 'undefined' && Object === ({}).constructor;");
    ASSERT_EQ(0, scope->invoke(check, nullptr, nullptr, 0));
    ASSERT_TRUE(scope->getBoolean("__returnValue"));
}

// Attacker uses Symbol.toPrimitive to poison coercion of all objects.
// After realm reset, numeric coercion of {valueOf: ...} must work normally.
TEST(WasmtimeScope, Security_CrossRequest_SymbolToPrimitivePoisoning) {
    GlobalEngineGuard engineGuard;
    std::unique_ptr<Scope> scope(engineGuard.engine().createScopeForCurrentThread(boost::none));
    ScriptingFunction fn = scope->createFunction(
        "try {"
        "  Object.defineProperty(Object.prototype, Symbol.toPrimitive, {"
        "    value: function() { return 'POISONED'; }, configurable: true"
        "  });"
        "} catch(e) {}"
        "return 1;");
    ASSERT_EQ(0, scope->invoke(fn, nullptr, nullptr, 0));

    scope->reset();

    ScriptingFunction check = scope->createFunction(
        "var obj = { valueOf: function() { return 42; } };"
        "return +obj === 42;");
    ASSERT_EQ(0, scope->invoke(check, nullptr, nullptr, 0));
    ASSERT_TRUE(scope->getBoolean("__returnValue"));
}

// Attacker uses Array[Symbol.species] to hijack derived array construction in
// map/filter/slice so outputs land in an attacker-controlled class.
// After realm reset, [1,2,3].map(f) must return a genuine Array.
TEST(WasmtimeScope, Security_CrossRequest_ArraySpeciesHijack) {
    GlobalEngineGuard engineGuard;
    std::unique_ptr<Scope> scope(engineGuard.engine().createScopeForCurrentThread(boost::none));
    ScriptingFunction fn = scope->createFunction(
        "try {"
        "  Object.defineProperty(Array, Symbol.species, {"
        "    get: function() {"
        "      function PoisonedArray() {}"
        "      PoisonedArray.prototype = Array.prototype;"
        "      PoisonedArray.__pwned__ = true;"
        "      return PoisonedArray;"
        "    }, configurable: true"
        "  });"
        "} catch(e) {}"
        "return 1;");
    ASSERT_EQ(0, scope->invoke(fn, nullptr, nullptr, 0));

    scope->reset();

    ScriptingFunction check = scope->createFunction(
        "var result = [1, 2, 3].map(function(x) { return x * 2; });"
        "return result[0] === 2 && result[1] === 4 && result[2] === 6"
        "    && typeof result.__pwned__ === 'undefined';");
    ASSERT_EQ(0, scope->invoke(check, nullptr, nullptr, 0));
    ASSERT_TRUE(scope->getBoolean("__returnValue"));
}

// Attacker plants data across multiple nested objects to defeat shallow scrubbing.
// All of it must be gone after realm reset.
TEST(WasmtimeScope, Security_CrossRequest_DeepGlobalStateDoesNotLeak) {
    GlobalEngineGuard engineGuard;
    std::unique_ptr<Scope> scope(engineGuard.engine().createScopeForCurrentThread(boost::none));
    ScriptingFunction fn = scope->createFunction(
        "globalThis.__a = { b: { c: { d: 'deep_secret' } } };"
        "globalThis.__arr = [1, 2, 3, { secret: 'in_array' }];"
        "(function() {"
        "  var captured = 'closure_secret';"
        "  globalThis.__fn = function() { return captured; };"
        "})();"
        "return 1;");
    ASSERT_EQ(0, scope->invoke(fn, nullptr, nullptr, 0));

    scope->reset();

    ScriptingFunction check = scope->createFunction(
        "return typeof globalThis.__a === 'undefined' &&"
        "       typeof globalThis.__arr === 'undefined' &&"
        "       typeof globalThis.__fn === 'undefined';");
    ASSERT_EQ(0, scope->invoke(check, nullptr, nullptr, 0));
    ASSERT_TRUE(scope->getBoolean("__returnValue"));
}

// Attacker mutates the Array constructor directly. Array is a fresh, non-shared object
// per child realm (_setupChildRealm() skips copyMissingProps() whenever pObj == cObj), so
// this must not be visible to the next request.
TEST(WasmtimeScope, Security_CrossRequest_ArrayConstructorMutationDoesNotLeak) {
    GlobalEngineGuard engineGuard;
    std::unique_ptr<Scope> scope(engineGuard.engine().createScopeForCurrentThread(boost::none));
    ScriptingFunction fn = scope->createFunction("Array.injected = 'poison'; return 1;");
    ASSERT_EQ(0, scope->invoke(fn, nullptr, nullptr, 0));

    scope->reset();

    ScriptingFunction check = scope->createFunction("return typeof Array.injected;");
    ASSERT_EQ(0, scope->invoke(check, nullptr, nullptr, 0));
    ASSERT_EQ("undefined", scope->getString("__returnValue"));
}

// Attacker mutates a types.js extension function (Array.tojson) instead of the constructor
// itself. The mutation must not survive reset(); the extension functions are frozen at startup
// along with the constructors, so the write does not take effect in the first place.
TEST(WasmtimeScope, Security_CrossRequest_SharedExtensionFunctionMutationLeaks) {
    GlobalEngineGuard engineGuard;
    std::unique_ptr<Scope> scope(engineGuard.engine().createScopeForCurrentThread(boost::none));
    ScriptingFunction fn = scope->createFunction("Array.tojson.injected = 'poison'; return 1;");
    ASSERT_EQ(0, scope->invoke(fn, nullptr, nullptr, 0));

    scope->reset();

    ScriptingFunction check = scope->createFunction("return typeof Array.tojson.injected;");
    ASSERT_EQ(0, scope->invoke(check, nullptr, nullptr, 0));
    ASSERT_EQ("undefined", scope->getString("__returnValue"));
}

// Same shared-extension-function attack as above, but targeting a MongoDB custom-type
// prototype method (ObjectId.prototype.tojson) rather than a standard built-in. types.js
// attaches these methods by reference and copyMissingProps() mirrors them into every child
// realm, so mutating one would otherwise leak across the realm boundary. _freezeBuiltins()
// walks the custom-type prototype chains and freezes each method value one level deep, which
// must prevent the mutation from taking hold or leaking.
TEST(WasmtimeScope, Security_CrossRequest_MongoTypeExtensionFunctionMutationDoesNotLeak) {
    GlobalEngineGuard engineGuard;
    std::unique_ptr<Scope> scope(engineGuard.engine().createScopeForCurrentThread(boost::none));
    ScriptingFunction fn =
        scope->createFunction("ObjectId.prototype.tojson.injected = 'poison'; return 1;");
    ASSERT_EQ(0, scope->invoke(fn, nullptr, nullptr, 0));

    scope->reset();

    ScriptingFunction check =
        scope->createFunction("return typeof ObjectId.prototype.tojson.injected;");
    ASSERT_EQ(0, scope->invoke(check, nullptr, nullptr, 0));
    ASSERT_EQ("undefined", scope->getString("__returnValue"));
}

// MaxKey/MinKey are frozen singleton instances (not constructors). An attacker attaching a
// property to the singleton must fail silently and must not leak to the next request.
TEST(WasmtimeScope, Security_CrossRequest_MaxMinKeySingletonPollutionDoesNotLeak) {
    GlobalEngineGuard engineGuard;
    std::unique_ptr<Scope> scope(engineGuard.engine().createScopeForCurrentThread(boost::none));
    ScriptingFunction fn =
        scope->createFunction("MaxKey.injected = 'poison'; MinKey.injected = 'poison'; return 1;");
    ASSERT_EQ(0, scope->invoke(fn, nullptr, nullptr, 0));

    scope->reset();

    ScriptingFunction check = scope->createFunction(
        "return typeof MaxKey.injected === 'undefined' &&"
        "       typeof MinKey.injected === 'undefined';");
    ASSERT_EQ(0, scope->invoke(check, nullptr, nullptr, 0));
    ASSERT_TRUE(scope->getBoolean("__returnValue"));
}

// ---------------------------------------------------------------------------
// Cross-scope isolation
// ---------------------------------------------------------------------------

// Two scopes from the same engine have independent global state.
TEST(WasmtimeScope, ScopeIsolation_IndependentGlobals) {
    WasmtimeScriptEngine engine;
    std::unique_ptr<Scope> scope1(engine.createScopeForCurrentThread(boost::none));
    std::unique_ptr<Scope> scope2(engine.createScopeForCurrentThread(boost::none));

    scope1->setNumber("x", 1.0);
    scope2->setNumber("x", 2.0);

    ASSERT_EQ(1.0, scope1->getNumber("x"));
    ASSERT_EQ(2.0, scope2->getNumber("x"));
}

// ---------------------------------------------------------------------------
// reset() scrubs cross-request state
// ---------------------------------------------------------------------------

// Direct globalThis property writes (bypassing setGlobal) must not survive reset().
// This is a security requirement: cross-request data leakage via globalThis pollution.
TEST(WasmtimeScope, Security_Reset_ClearsDirectGlobalThisWrites) {
    GlobalEngineGuard engineGuard;
    std::unique_ptr<Scope> scope(engineGuard.engine().createScopeForCurrentThread(boost::none));

    // Write directly to globalThis — bypasses _userGlobalNames tracking.
    ScriptingFunction pollute =
        scope->createFunction("globalThis.__secret__ = 'leaked'; return 1;");
    ASSERT_EQ(0, scope->invoke(pollute, nullptr, nullptr, 0));

    scope->reset();

    // After reset, the property must be gone.
    ScriptingFunction check =
        scope->createFunction("return typeof globalThis.__secret__ === 'undefined';");
    ASSERT_EQ(0, scope->invoke(check, nullptr, nullptr, 0));
    ASSERT_TRUE(scope->getBoolean("__returnValue"));
}

// The engine removes some internal names from the global during setup (the function-source parse
// helper, Reflect, BSONAwareMap). Globals that user JS creates under those names are user state,
// so they must not survive reset() into the next operation.
TEST(WasmtimeScope, Security_Reset_ClearsGlobalsNamedLikeRemovedInternals) {
    GlobalEngineGuard engineGuard;
    std::unique_ptr<Scope> scope(engineGuard.engine().createScopeForCurrentThread(boost::none));

    ScriptingFunction plant = scope->createFunction(
        "globalThis.__parseJSFunctionOrExpression = 1;"
        "globalThis.Reflect = 2;"
        "globalThis.BSONAwareMap = 3;"
        "return 1;");
    ASSERT_EQ(0, scope->invoke(plant, nullptr, nullptr, 0));

    scope->reset();

    ScriptingFunction check = scope->createFunction(
        "return [typeof globalThis.__parseJSFunctionOrExpression, typeof globalThis.Reflect,"
        "        typeof globalThis.BSONAwareMap].join();");
    ASSERT_EQ(0, scope->invoke(check, nullptr, nullptr, 0));
    ASSERT_EQ("undefined,undefined,undefined", scope->getString("__returnValue"));
}

// Non-enumerable properties written to globalThis must not survive reset().
TEST(WasmtimeScope, Security_Reset_ClearsNonEnumerableGlobalWrites) {
    GlobalEngineGuard engineGuard;
    std::unique_ptr<Scope> scope(engineGuard.engine().createScopeForCurrentThread(boost::none));

    ScriptingFunction pollute = scope->createFunction(
        "Object.defineProperty(globalThis, '__hidden__', "
        "  { value: 'leaked', enumerable: false, configurable: true });"
        "return 1;");
    ASSERT_EQ(0, scope->invoke(pollute, nullptr, nullptr, 0));

    scope->reset();

    ScriptingFunction check =
        scope->createFunction("return typeof globalThis.__hidden__ === 'undefined';");
    ASSERT_EQ(0, scope->invoke(check, nullptr, nullptr, 0));
    ASSERT_TRUE(scope->getBoolean("__returnValue"));
}

// Object.prototype pollution must not persist across reset().
TEST(WasmtimeScope, Security_Reset_ClearsPrototypePollution) {
    GlobalEngineGuard engineGuard;
    std::unique_ptr<Scope> scope(engineGuard.engine().createScopeForCurrentThread(boost::none));

    ScriptingFunction pollute =
        scope->createFunction("Object.prototype.__evil__ = 'leaked'; return 1;");
    ASSERT_EQ(0, scope->invoke(pollute, nullptr, nullptr, 0));

    scope->reset();

    ScriptingFunction check = scope->createFunction("return typeof ({}).__evil__ === 'undefined';");
    ASSERT_EQ(0, scope->invoke(check, nullptr, nullptr, 0));
    ASSERT_TRUE(scope->getBoolean("__returnValue"));
}

// Replacing built-in functions (e.g. Math.abs) must not persist across reset().
TEST(WasmtimeScope, Security_Reset_RestoresBuiltinFunctions) {
    GlobalEngineGuard engineGuard;
    std::unique_ptr<Scope> scope(engineGuard.engine().createScopeForCurrentThread(boost::none));

    ScriptingFunction pollute =
        scope->createFunction("Math.abs = function() { return 99; }; return 1;");
    ASSERT_EQ(0, scope->invoke(pollute, nullptr, nullptr, 0));

    scope->reset();

    ScriptingFunction check = scope->createFunction("return Math.abs(-1) === 1;");
    ASSERT_EQ(0, scope->invoke(check, nullptr, nullptr, 0));
    ASSERT_TRUE(scope->getBoolean("__returnValue"));
}

// Properties attached to a cached function object must not survive reset().
TEST(WasmtimeScope, Security_Reset_ClearsFunctionSlotState) {
    GlobalEngineGuard engineGuard;
    std::unique_ptr<Scope> scope(engineGuard.engine().createScopeForCurrentThread(boost::none));

    // Compile the function once — it will be cached in _slots.
    ScriptingFunction fn = scope->createFunction("return 1;");
    ASSERT_EQ(0, scope->invoke(fn, nullptr, nullptr, 0));

    // Stash data on the function object itself.
    ScriptingFunction stash = scope->createFunction(
        "var fns = Object.keys(globalThis).map(function(k) { return globalThis[k]; })"
        "  .filter(function(v) { return typeof v === 'function'; });"
        "if (fns.length > 0) { fns[0].__stash__ = 'SENSITIVE_DATA'; }"
        "return 1;");
    ASSERT_EQ(0, scope->invoke(stash, nullptr, nullptr, 0));

    scope->reset();

    // Re-invoke the cached function handle — __stash__ must be gone.
    ScriptingFunction check = scope->createFunction(
        "var leaked = false;"
        "var fns = Object.keys(globalThis).map(function(k) { return globalThis[k]; })"
        "  .filter(function(v) { return typeof v === 'function'; });"
        "for (var i = 0; i < fns.length; i++) {"
        "  if (fns[i].__stash__ !== undefined) { leaked = true; break; }"
        "}"
        "return !leaked;");
    ASSERT_EQ(0, scope->invoke(check, nullptr, nullptr, 0));
    ASSERT_TRUE(scope->getBoolean("__returnValue"));
}
