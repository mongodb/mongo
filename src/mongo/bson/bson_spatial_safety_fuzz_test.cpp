// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/bson/bson_validate.h"
#include "mongo/bson/bsonelement.h"
#include "mongo/bson/bsonelementvalue.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/bsontypes.h"
#include "mongo/bson/simple_bsonelement_comparator.h"
#include "mongo/logv2/log.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/shared_buffer.h"

#include <array>
#include <concepts>
#include <csignal>
#include <cstddef>
#include <cstring>
#include <functional>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <vector>

#include "fuzztest/fuzztest.h"

namespace mongo {
namespace {

/**
 * Sink that prevents the compiler from eliminating dead reads in optimized builds.
 */
template <typename... Args>
[[clang::optnone]] void doNotOptimize(const Args&...) {}

/**
 * Stand-in for a `void` result, so that `void`-returning calls can be handled uniformly with
 * the rest (for example by passing the result to `doNotOptimize`).
 */
struct FakeVoid {};

/**
 * Like `std::invoke`, but a `void` result is returned as a `FakeVoid`.
 */
template <typename Fn, typename... Args>
decltype(auto) invokeWithFakeVoid(Fn&& fn, Args&&... args) {
    auto call = [&]() -> decltype(auto) {
        return std::invoke(std::forward<Fn>(fn), std::forward<Args>(args)...);
    };
    if constexpr (std::is_void_v<decltype(call())>) {
        call();
        return FakeVoid{};
    } else {
        return call();
    }
}

/**
 * Utility to be used on the BSONObj and BSONElement API to ignore `DBException`s, which are
 * not buffer overreads.
 */
template <typename Fn, typename... Args>
void invokeAndIgnoreDBExceptions(Fn&& fn, Args&&... args) {
    try {
        doNotOptimize(invokeWithFakeVoid(std::forward<Fn>(fn), std::forward<Args>(args)...));
    } catch (const DBException&) {
    }
}

template <typename Fn, typename Obj, typename... Args>
void invokeAndApplyBsonObjDBExceptionBehavior(Fn&& fn, Obj& obj, Args&&... args) {
    try {
        doNotOptimize(invokeWithFakeVoid(std::forward<Fn>(fn), obj, std::forward<Args>(args)...));
    } catch (const DBException&) {
        /* if a throw happens ensure the bson obj is considered invalid */
        EXPECT_FALSE(validateBSON(obj).isOK());
    }
}

/**
 * Behaves like `std::function<void(Args...)>`, but accepts a callable with any return type.
 * The result is always passed to `doNotOptimize` rather than being silently dropped, so the
 * compiler cannot eliminate the call or the reads that produced the result.
 */
template <typename... Args>
class DiscardingFunction {
public:
    template <typename F>
    requires(!std::same_as<std::remove_cvref_t<F>, DiscardingFunction> &&
             std::invocable<std::decay_t<F>&, Args...>)
    explicit(false) DiscardingFunction(F&& f)
        : _fn([f = std::forward<F>(f)](Args... args) mutable {
              doNotOptimize(invokeWithFakeVoid(f, std::forward<Args>(args)...));
          }) {}

    void operator()(Args... args) const {
        _fn(std::forward<Args>(args)...);
    }

private:
    std::function<void(Args...)> _fn;
};

/**
 * Multiple call variant of `invokeAndIgnoreDBExceptions`.
 */
template <typename T>
void exerciseCalls(T& target, const std::vector<DiscardingFunction<T&>>& calls) {
    for (const auto& call : calls) {
        if constexpr (std::same_as<std::remove_cvref_t<T>, BSONObj>) {
            invokeAndApplyBsonObjDBExceptionBehavior(call, target);
        } else {
            invokeAndIgnoreDBExceptions(call, target);
        }
    }
}

void exerciseObject(const BSONObj& obj, int depth);

void exerciseElement(const BSONElement& el, int depth) {
    static const std::vector<DiscardingFunction<const BSONElement&>> calls{
        &BSONElement::size,
        &BSONElement::valuesize,
        &BSONElement::fieldNameStringData,
        [](const BSONElement& e) {
            return std::string_view(e.fieldName(), e.fieldNameSize() ? e.fieldNameSize() - 1 : 0);
        },
        &BSONElement::isABSONObj,
        &BSONElement::isNumber,
        &BSONElement::isNull,
        [](const BSONElement& e) { return e.isBinData(BinDataType::BinDataGeneral); },
        &BSONElement::trueValue,
        &BSONElement::isNaN,
        &BSONElement::valueStringData,
        &BSONElement::valueStringDataSafe,
        &BSONElement::valuestrsize,
        &BSONElement::objsize,
        &BSONElement::str,
        &BSONElement::String,
        &BSONElement::checkAndGetStringData,
        &BSONElement::_asCode,
        &BSONElement::_binDataVector,
        &BSONElement::uuid,
        &BSONElement::md5,
        &BSONElement::regex,
        &BSONElement::regexFlags,
        &BSONElement::dbrefNS,
        &BSONElement::dbrefOID,
        &BSONElement::codeWScopeCode,
        &BSONElement::codeWScopeCodeLen,
        &BSONElement::codeWScopeScopeData,
        &BSONElement::_numberDouble,
        &BSONElement::_numberInt,
        &BSONElement::_numberDecimal,
        &BSONElement::_numberLong,
        &BSONElement::numberDouble,
        &BSONElement::number,
        &BSONElement::safeNumberDouble,
        &BSONElement::numberInt,
        &BSONElement::safeNumberInt,
        &BSONElement::numberLong,
        &BSONElement::safeNumberLong,
        &BSONElement::safeNumberLongForHash,
        &BSONElement::exactNumberLong,
        &BSONElement::parseIntegerElementToLong,
        &BSONElement::parseIntegerElementToNonNegativeLong,
        &BSONElement::parseIntegerElementToInt,
        &BSONElement::parseIntegerElementToNonNegativeInt,
        &BSONElement::numberDecimal,
        &BSONElement::Number,
        &BSONElement::Double,
        &BSONElement::Int,
        &BSONElement::Long,
        &BSONElement::Decimal,
        &BSONElement::boolean,
        &BSONElement::booleanSafe,
        &BSONElement::Bool,
        &BSONElement::date,
        &BSONElement::Date,
        &BSONElement::timestamp,
        &BSONElement::timestampTime,
        &BSONElement::timestampInc,
        &BSONElement::timestampValue,
        &BSONElement::OID,
        &BSONElement::__oid,
        &BSONElement::Obj,
        &BSONElement::Array,
        &BSONElement::embeddedObjectUserCheck,
        [](const BSONElement& e) {
            Date_t v{};
            e.Val(v);
            doNotOptimize(v);
        },
        [](const BSONElement& e) {
            long long v = 0;
            e.Val(v);
            doNotOptimize(v);
        },
        [](const BSONElement& e) {
            Decimal128 v;
            e.Val(v);
            doNotOptimize(v);
        },
        [](const BSONElement& e) {
            bool v = false;
            e.Val(v);
            doNotOptimize(v);
        },
        [](const BSONElement& e) {
            BSONObj v;
            e.Val(v);
            doNotOptimize(v);
        },
        [](const BSONElement& e) {
            OID v;
            e.Val(v);
            doNotOptimize(v);
        },
        [](const BSONElement& e) {
            int v = 0;
            e.Val(v);
            doNotOptimize(v);
        },
        [](const BSONElement& e) {
            double v = 0.0;
            e.Val(v);
            doNotOptimize(v);
        },
        [](const BSONElement& e) {
            std::string v;
            e.Val(v);
            doNotOptimize(v);
        },
        [](const BSONElement& e) {
            int v = 0;
            doNotOptimize(e.binData(v), v);
        },
        [](const BSONElement& e) {
            int v = 0;
            doNotOptimize(e.binDataClean(v), v);
        },
        [](const BSONElement& e) { return e.binDataType(); },
        [](const BSONElement& e) { return e["a"]; },
        [](const BSONElement& e) {
            int v = 0;
            doNotOptimize(e.tryCoerce(&v), v);
        },
        [](const BSONElement& e) {
            long long v = 0;
            doNotOptimize(e.tryCoerce(&v), v);
        },
        [](const BSONElement& e) {
            double v = 0.0;
            doNotOptimize(e.tryCoerce(&v), v);
        },
        [](const BSONElement& e) {
            bool v = false;
            doNotOptimize(e.tryCoerce(&v), v);
        },
        [](const BSONElement& e) {
            std::string v;
            doNotOptimize(e.tryCoerce(&v), v);
        },
        [](const BSONElement& e) {
            Decimal128 v;
            doNotOptimize(e.tryCoerce(&v), v);
        },
        [](const BSONElement& e) {
            std::vector<std::string> v;
            doNotOptimize(e.coerce(&v), v);
        },
        [](const BSONElement& e) { return e.toString(); },
        [](const BSONElement& e) {
            // TODO: For this case, jsonString on an eoo (or an invalid type) would fail.
            // It should be discussed if the MONGO_UNREACHABLE internal to jsonString should
            // be changed to a tassert. Or if the failure should be silenced in fuzz tests.
            if (!e.eoo()) {
                doNotOptimize(e.jsonString(ExtendedCanonicalV2_0_0, false));
            }
        },
        [](const BSONElement& e) {
            if (!e.eoo()) {
                doNotOptimize(e.jsonString(ExtendedRelaxedV2_0_0, false));
            }
        },
        [](const BSONElement& e) {
            if (!e.eoo()) {
                doNotOptimize(e.jsonString(LegacyStrict, false));
            }
        },
        [](const BSONElement& e) {
            // Calling `wrap()` on an eoo element is an invariant.
            if (!e.eoo()) {
                doNotOptimize(e.wrap());
            }
        },
        [](const BSONElement& e) {
            if (!e.eoo()) {
                doNotOptimize(e.wrap("x"));
            }
        },
    };
    exerciseCalls(el, calls);

    // These recurse with `depth`, so they can't be part of the stateless `calls`.
    invokeAndIgnoreDBExceptions([&] { exerciseObject(el.embeddedObject(), depth + 1); });
    invokeAndIgnoreDBExceptions([&] { exerciseObject(el.codeWScopeObject(), depth + 1); });
}

void exerciseObject(const BSONObj& obj, int depth) {
    // Constants limiting the fuzz test from infinitely iterating through BSONObj.
    static constexpr int kMaxDepth = 8;
    static constexpr int kMaxElemsIterated = 32;
    if (depth > kMaxDepth) {
        return;
    }
    // Iterates `o` with the STL-style `BSONObjStlIterator` (`begin()`/`end()`) and exercises each
    // element, recursing into nested objects.
    auto exerciseAllElements = [&](const BSONObj& o) {
        auto it = o.begin();
        const auto end = o.end();
        for (int n = 0; it != end && n < kMaxElemsIterated; ++n, ++it) {
            exerciseElement(*it, depth);
        }

        // Iterator has possibly passed the end iterator.
        invokeAndIgnoreDBExceptions([&] { ++it; });
    };
    // Iterates `o` with the older `BSONObjIterator` (`more()`/`next()`), fetching each element
    // without exercising it.
    auto fetchAllElements = [&](const BSONObj& o) {
        BSONObjIterator it(o);
        for (int n = 0; it.more() && n < kMaxElemsIterated; ++n) {
            invokeAndIgnoreDBExceptions([&] { return *it; });
            doNotOptimize(it.next());
        }

        // Iterator has possibly passed the end iterator.
        exerciseCalls(it,
                      {
                          &BSONObjIterator::next,
                          &BSONObjIterator::operator*,
                          &BSONObjIterator::next,
                      });
    };
    const std::vector<DiscardingFunction<const BSONObj&>> calls{
        &BSONObj::objsize,
        &BSONObj::isEmpty,
        &BSONObj::firstElementType,
        &BSONObj::firstElementFieldName,
        &BSONObj::firstElementFieldNameStringData,
        // The elements returned by `firstElement` and `fetchAllElements` are only fetched, not
        // exercised. Every element is fully exercised (and recursed into) exactly once, by
        // `exerciseAllElements`. Exercising them again here would repeat the same accessor calls,
        // and recurse into nested objects once more per visit, so the cost would grow
        // exponentially with nesting depth.
        &BSONObj::firstElement,
        fetchAllElements,
        exerciseAllElements,
        [](const BSONObj& o) { return o[0]; },
        &BSONObj::nFields,
        &BSONObj::couldBeArray,
        &BSONObj::hasFieldNames,
        [](const BSONObj& o) { return o.getFieldNames<std::set<std::string>>(); },
        [](const BSONObj& o) {
            std::array<BSONElement, 2> fields;
            o.getFields(std::array<std::string_view, 2>{"a", "s"}, &fields);
            doNotOptimize(fields);
        },
        &BSONObj::storageValidEmbedded,
        [](const BSONObj& o) { return o.isPrefixOf(o, SimpleBSONElementComparator::kInstance); },
        [](const BSONObj& o) { return o.isFieldNamePrefixOf(o); },
        [](const BSONObj& o) { return o.redact(); },
        &BSONObj::clientReadable,
        &BSONObj::hexDump,
        &BSONObj::stripFieldNames,
        [](const BSONObj& o) { return o.toString(); },
        [](const BSONObj& o) { return o.jsonString(ExtendedCanonicalV2_0_0, 0); },
        [](const BSONObj& o) { return o.jsonString(ExtendedRelaxedV2_0_0, 0); },
        [](const BSONObj& o) { return o.jsonString(LegacyStrict, 0); },
        [](const BSONObj& o) { return o.woCompare(o); },
        [](const BSONObj& o) { return o.binaryEqual(o); },
        &BSONObj::copy,
        [](const BSONObj& o) { return o.getOwned(); },
        [](const BSONObj& o) { return BSONObj(o.objdata()).getOwned(); },
        [](const BSONObj& o) {
            if (o.isOwned()) {
                doNotOptimize(BSONObj(o.objdata()).shareOwnershipWith(o));
                doNotOptimize(BSONObj(o.objdata()).shareOwnershipWith(o.sharedBuffer()));
            }
        },
    };
    exerciseCalls(obj, calls);
}

class BSONSpatialSafetyFuzzTestBase {
public:
    BSONSpatialSafetyFuzzTestBase() {
        // Ignore the debugger trap (which fails the fuzz test) used by some assertions.
        std::signal(SIGTRAP, SIG_IGN);

        // Malformed input is expected to trip tasserts constantly, so downgrade them
        // to uasserts so they don't bloat the log.
        bson_details::setUassertedBSONOverread_ForTest(true);

        // The same inputs also log every failed assertion. Formatting and flushing those lines
        // dominates the runtime, so only log severe messages.
        logv2::LogManager::global().getGlobalSettings().setMinimumLoggedSeverity(
            logv2::LogComponent::kDefault, logv2::LogSeverity::Severe());
    }

    // Copies raw bytes into a SharedBuffer.
    static SharedBuffer createBuffer(const std::string& rawBytes) {
        const size_t size = rawBytes.size();
        auto storage = SharedBuffer::allocate(size);
        std::memcpy(storage.get(), rawBytes.data(), size);
        return storage;
    }
};

class BSONObjSpatialSafetyFuzzTest : public BSONSpatialSafetyFuzzTestBase {
public:
    // Seed inputs as "hints" to the fuzz test. The many different types means the fuzz test
    // has immediate coverage of various type specific methods. This is not required, but helps
    // with the fuzz test coverage "ramp up".
    static inline const std::string kRichDocStr = [] {
        const char bin[] = {'x', 'y'};
        // Used for coverage for BinDataType::ByteArrayDeprecated.
        const char deprecatedBin[] = {2, 0, 0, 0, 'x', 'y'};
        const BSONObj doc =
            BSONObjBuilder{}
                .append("a", 1)
                .append("s", "hello")
                .append("sym", BSONSymbol("sym"))
                .append("code", BSONCode("f()"))
                .append("b", BSONBinData(bin, sizeof(bin), BinDataType::BinDataGeneral))
                .append("b2",
                        BSONBinData(
                            deprecatedBin, sizeof(deprecatedBin), BinDataType::ByteArrayDeprecated))
                .append("o", BSON("n" << 1))
                .append("arr", BSON_ARRAY(1 << "two" << BSON("k" << true)))
                .append("r", BSONRegEx("pat", "im"))
                .append("d", BSONDBRef("db.coll", OID()))
                .append("c", BSONCodeWScope("function(){}", BSON("x" << 42)))
                .append("dbl", 3.14)
                .append("lng", 99LL)
                .append("dec", Decimal128(1))
                .append("bool", true)
                .append("dt", Date_t::fromMillisSinceEpoch(1000))
                .append("oid", OID())
                .appendNull("null")
                .appendUndefined("undef")
                .append("ts", Timestamp(Seconds(1), 2))
                .obj();
        return std::string(doc.objdata(), static_cast<size_t>(doc.objsize()));
    }();
    static inline const std::string kEmptyDocStr = [] {
        const BSONObj doc;
        return std::string(doc.objdata(), static_cast<size_t>(doc.objsize()));
    }();

    void FuzzBSONObjBufferOverread(const std::string& rawBytes) {
        auto storage = createBuffer(rawBytes);

        std::optional<BSONObj> obj;

        // Test BSONObj construction with a ConstSharedBuffer.
        invokeAndIgnoreDBExceptions([&] { obj.emplace(storage); });
        if (!obj) {
            return;
        }

        exerciseObject(*obj, /*depth=*/0);
    }

    void FuzzBSONObjFieldAccess(const std::string& rawBytes, const std::string& fieldName) {
        auto storage = createBuffer(rawBytes);

        std::optional<BSONObj> obj;
        invokeAndIgnoreDBExceptions([&] { obj.emplace(storage); });
        if (!obj) {
            return;
        }

        const std::vector<DiscardingFunction<BSONObj&>> calls{
            [&](const BSONObj& o) { exerciseElement(o.getField(fieldName), /*depth=*/0); },
            [&](const BSONObj& o) { return o[fieldName]; },
            [&](const BSONObj& o) { return o.hasField(fieldName); },
            [&](const BSONObj& o) { return o.hasElement(fieldName); },
            [&](const BSONObj& o) { return o.getStringField(fieldName); },
            [&](const BSONObj& o) { return o.getIntField(fieldName); },
            [&](const BSONObj& o) { return o.getBoolField(fieldName); },
            [&](const BSONObj& o) { return o.getObjectField(fieldName); },
        };
        exerciseCalls(*obj, calls);
    }
};

class BSONElementSpatialSafetyFuzzTest : public BSONSpatialSafetyFuzzTestBase {
public:
    // Seed with each individual element from `kRichDocStr` so all BSON types are immediately
    // represented in the element corpus.
    static inline const std::vector<std::tuple<std::string>> kElementSeeds = [] {
        std::vector<std::tuple<std::string>> seeds;
        const BSONObj richDoc(BSONObjSpatialSafetyFuzzTest::kRichDocStr.data());
        for (const auto& elem : richDoc) {
            seeds.emplace_back(std::string(elem.rawdata(), static_cast<size_t>(elem.size())));
        }
        seeds.emplace_back("");
        return seeds;
    }();

    // Seeds for comparison of two elements should be two of the same element. Here, we represent
    // that with the tuple (`baseBytes` : std::string, `mutationOffset` : uint32_t, and
    // `mutationBytes` : std::string). `mutationOffset` and `mutationBytes` determine how much of
    // `baseBytes` should be changed for the comparison element, and start at 0 and "" so that
    // fuzz test starts at 2 of the same element before comparison.
    static inline const std::vector<std::tuple<std::string, uint32_t, std::string>>
        kComparisonSeeds = [] {
            std::vector<std::tuple<std::string, uint32_t, std::string>> seeds;
            for (const auto& [bytes] : kElementSeeds) {
                seeds.emplace_back(bytes, 0u, std::string());
            }
            return seeds;
        }();

    void FuzzBSONElementBufferOverread(const std::string& rawBytes) {
        auto storage = createBuffer(rawBytes);

        std::optional<BSONElement> elem;

        // Test the "untrusted" span constructor for BSONElement, which is not covered by the
        // BSONObj fuzz test.
        invokeAndIgnoreDBExceptions(
            [&] { elem.emplace(std::span<const char>(storage.get(), rawBytes.size())); });
        if (!elem) {
            return;
        }

        exerciseElement(*elem, /*depth=*/0);
    }

    void FuzzBSONElementComparison(const std::string& baseBytes,
                                   uint32_t mutationOffset,
                                   const std::string& mutationBytes) {
        // Construct `rhsBytes` as a mutated copy of `baseBytes` rather than an independent
        // buffer. Comparing two unrelated random buffers rarely produces two valid elements with
        // matching types. Mutating a part of `baseBytes` has a higher chance of preserving the
        // element's type and size while varying its field name or value.
        std::string rhsBytes = baseBytes;
        if (!rhsBytes.empty() && !mutationBytes.empty()) {
            const size_t offset = static_cast<size_t>(mutationOffset) % rhsBytes.size();
            const size_t len = std::min(mutationBytes.size(), rhsBytes.size() - offset);
            std::memcpy(rhsBytes.data() + offset, mutationBytes.data(), len);
        }

        auto lhsStorage = createBuffer(baseBytes);
        auto rhsStorage = createBuffer(rhsBytes);

        std::optional<BSONElement> lhs;
        std::optional<BSONElement> rhs;
        invokeAndIgnoreDBExceptions([&] {
            lhs.emplace(std::span<const char>(lhsStorage.get(), baseBytes.size()));
            rhs.emplace(std::span<const char>(rhsStorage.get(), rhsBytes.size()));
        });
        if (!lhs || !rhs) {
            return;
        }

        const std::vector<DiscardingFunction<const BSONElement&>> calls{
            [&](const BSONElement& l) { return l.binaryEqual(*rhs); },
            [&](const BSONElement& l) { return l.binaryEqualValues(*rhs); },
            [&](const BSONElement& l) {
                return l.woCompare(*rhs, BSONElement::ComparisonRules::kConsiderFieldName);
            },
            [&](const BSONElement& l) { return l.woCompare(*rhs, 0); },
            [&](const BSONElement& l) { return BSONElement::compareElements(l, *rhs, 0, nullptr); },
        };
        exerciseCalls(std::as_const(*lhs), calls);
    }
};

FUZZ_TEST_F(BSONObjSpatialSafetyFuzzTest, FuzzBSONObjBufferOverread)
    .WithSeeds({{BSONObjSpatialSafetyFuzzTest::kRichDocStr},
                {BSONObjSpatialSafetyFuzzTest::kEmptyDocStr}});

FUZZ_TEST_F(BSONObjSpatialSafetyFuzzTest, FuzzBSONObjFieldAccess)
    .WithSeeds({{BSONObjSpatialSafetyFuzzTest::kRichDocStr, "a"},
                {BSONObjSpatialSafetyFuzzTest::kEmptyDocStr, ""}});

FUZZ_TEST_F(BSONElementSpatialSafetyFuzzTest, FuzzBSONElementBufferOverread)
    .WithSeeds(BSONElementSpatialSafetyFuzzTest::kElementSeeds);

FUZZ_TEST_F(BSONElementSpatialSafetyFuzzTest, FuzzBSONElementComparison)
    .WithSeeds(BSONElementSpatialSafetyFuzzTest::kComparisonSeeds);

// Sanity check for seed inputs.
TEST(BSONSpatialSafetyFuzzTest, HarnessAcceptsValidObject) {
    BSONObjSpatialSafetyFuzzTest objFixture;
    for (const auto& bytes :
         {BSONObjSpatialSafetyFuzzTest::kRichDocStr, BSONObjSpatialSafetyFuzzTest::kEmptyDocStr}) {
        objFixture.FuzzBSONObjBufferOverread(bytes);
    }
}

}  // namespace
}  // namespace mongo

/**
 * Read by the ASAN runtime at startup (it must be a global `extern "C"` symbol).
 *
 * Malformed input makes these tests throw and catch thousands of `DBException`s per input. With
 * `detect_stack_use_after_return` enabled, ASAN garbage-collects its fake stack on every throw,
 * which was over half of the runtime. This test targets buffer overreads, not use-after-return, so
 * it is turned off to let the fuzzer run more inputs per second.
 */
extern "C" const char* __asan_default_options() {
    return "detect_stack_use_after_return=0";
}
