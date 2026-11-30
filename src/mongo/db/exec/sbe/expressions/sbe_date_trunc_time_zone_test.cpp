// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/exec/sbe/expression_test_base.h"
#include "mongo/db/exec/sbe/expressions/expression.h"
#include "mongo/db/exec/sbe/expressions/sbe_fn_names.h"
#include "mongo/db/exec/sbe/sbe_block_test_helpers.h"
#include "mongo/db/exec/sbe/values/block_interface.h"
#include "mongo/db/exec/sbe/values/slot.h"
#include "mongo/db/exec/sbe/values/value.h"
#include "mongo/db/query/datetime/date_time_support.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/str.h"
#include "mongo/util/time_support.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include <timelib.h>

namespace mongo::sbe {
namespace {

constexpr long long kNotADate = std::numeric_limits<long long>::min();
constexpr long long kSecondMillis = 1000LL;
constexpr long long kMinuteMillis = 60 * kSecondMillis;
constexpr long long kHourMillis = 60 * kMinuteMillis;

struct DateTruncConfig {
    std::string zoneName;
    std::string unit;
    long long binSize;
    std::string startOfWeek;
};

struct Mismatches {
    long long count{0};
    std::string first;
};

const std::vector<std::string> kHardZoneNames = {
    "America/Havana", "America/New_York", "America/Toronto", "Australia/Lord_Howe", "Pacific/Apia"};

std::vector<long long> clockChangesMillis(const TimeZone& zone) {
    constexpr long long kFirstSeconds = -2208988800LL;
    constexpr long long kLastSeconds = 1893456000LL;
    constexpr long long kLastRuleYear = 2030;

    const timelib_tzinfo* tzInfo = zone.getTzInfo();
    std::vector<long long> candidates(tzInfo->trans, tzInfo->trans + tzInfo->bit64.timecnt);
    if (tzInfo->posix_info && tzInfo->posix_info->dst_end) {
        for (long long year = 1970; year <= kLastRuleYear; ++year) {
            timelib_posix_transitions transitions{};
            timelib_get_transitions_for_year(
                const_cast<timelib_tzinfo*>(tzInfo), year, &transitions);
            candidates.insert(
                candidates.end(), transitions.times, transitions.times + transitions.count);
        }
    }
    std::sort(candidates.begin(), candidates.end());
    candidates.erase(std::unique(candidates.begin(), candidates.end()), candidates.end());

    std::vector<long long> changes;
    for (auto seconds : candidates) {
        if (seconds <= kFirstSeconds || seconds >= kLastSeconds) {
            continue;
        }
        const auto before = zone.utcOffset(Date_t::fromMillisSinceEpoch((seconds - 1) * 1000));
        const auto after = zone.utcOffset(Date_t::fromMillisSinceEpoch(seconds * 1000));
        if (before != after) {
            changes.push_back(seconds * 1000);
        }
    }
    return changes;
}

std::vector<long long> repeatedDatesAround(const std::vector<long long>& changesMillis) {
    constexpr long long kOffsetsMillis[] = {-26 * kHourMillis,
                                            -13 * kHourMillis,
                                            -kHourMillis,
                                            -1,
                                            0,
                                            15 * kMinuteMillis,
                                            kHourMillis,
                                            13 * kHourMillis,
                                            26 * kHourMillis};
    constexpr int kPasses = 3;

    std::vector<long long> datesMillis;
    for (auto changeMillis : changesMillis) {
        for (int pass = 0; pass < kPasses; ++pass) {
            for (auto offsetMillis : kOffsetsMillis) {
                datesMillis.push_back(changeMillis + offsetMillis);
            }
        }
    }
    return datesMillis;
}

class SBEDateTruncTimeZoneTest : public EExpressionTestFixture {
protected:
    SBEDateTruncTimeZoneTest() {
        const auto timezoneDBSlot = bindAccessor(&_timezoneDBAccessor);
        const auto dateSlot = bindAccessor(&_dateAccessor);
        const auto unitSlot = bindAccessor(&_unitAccessor);
        const auto binSizeSlot = bindAccessor(&_binSizeAccessor);
        const auto timezoneSlot = bindAccessor(&_timezoneAccessor);
        const auto startOfWeekSlot = bindAccessor(&_startOfWeekAccessor);
        const auto blockSlot = bindAccessor(&_blockAccessor);
        const auto bitsetSlot = bindAccessor(&_bitsetAccessor);

        _oneAtATime =
            compileExpression(*makeE<EFunction>(EFn::kDateTrunc,
                                                makeEs(makeE<EVariable>(timezoneDBSlot),
                                                       makeE<EVariable>(dateSlot),
                                                       makeE<EVariable>(unitSlot),
                                                       makeE<EVariable>(binSizeSlot),
                                                       makeE<EVariable>(timezoneSlot),
                                                       makeE<EVariable>(startOfWeekSlot))));
        _asBlock = compileExpression(*makeE<EFunction>(EFn::kValueBlockDateTrunc,
                                                       makeEs(makeE<EVariable>(bitsetSlot),
                                                              makeE<EVariable>(blockSlot),
                                                              makeE<EVariable>(timezoneDBSlot),
                                                              makeE<EVariable>(unitSlot),
                                                              makeE<EVariable>(binSizeSlot),
                                                              makeE<EVariable>(timezoneSlot),
                                                              makeE<EVariable>(startOfWeekSlot))));
        _timezoneDBAccessor.reset(value::TypeTags::timeZoneDB,
                                  value::bitcastFrom<TimeZoneDatabase*>(&_timeZoneDatabase));
        _dateSlot = dateSlot;
        _timezoneDBEnvSlot = registerSlot("timeZoneDB",
                                          value::TypeTags::timeZoneDB,
                                          value::bitcastFrom<TimeZoneDatabase*>(&_timeZoneDatabase),
                                          false);
    }

    void use(const DateTruncConfig& config) {
        _unit.emplace(value::TagValueOwned::fromRaw(value::makeNewString(config.unit)));
        _timezone.emplace(value::TagValueOwned::fromRaw(value::makeNewString(config.zoneName)));
        _startOfWeek.emplace(
            value::TagValueOwned::fromRaw(value::makeNewString(config.startOfWeek)));
        _unitAccessor.reset(_unit->tag(), _unit->value());
        _timezoneAccessor.reset(_timezone->tag(), _timezone->value());
        _startOfWeekAccessor.reset(_startOfWeek->tag(), _startOfWeek->value());
        _binSizeAccessor.reset(value::TypeTags::NumberInt64,
                               value::bitcastFrom<int64_t>(config.binSize));
    }

    std::unique_ptr<vm::CodeFragment> compileWithConstantSettings(const DateTruncConfig& config) {
        return compileExpression(
            *makeE<EFunction>(EFn::kDateTrunc,
                              makeEs(makeE<EVariable>(_timezoneDBEnvSlot),
                                     makeE<EVariable>(_dateSlot),
                                     makeE<EConstant>(config.unit),
                                     makeE<EConstant>(value::TypeTags::NumberInt64,
                                                      value::bitcastFrom<int64_t>(config.binSize)),
                                     makeE<EConstant>(config.zoneName),
                                     makeE<EConstant>(config.startOfWeek))));
    }

    std::vector<long long> truncateOneAtATime(const vm::CodeFragment* compiled,
                                              const std::vector<long long>& datesMillis) {
        std::vector<long long> results;
        results.reserve(datesMillis.size());
        for (auto dateMillis : datesMillis) {
            _dateAccessor.reset(value::TypeTags::Date, value::bitcastFrom<int64_t>(dateMillis));
            const auto result = value::TagValueOwned::fromRaw(runCompiledExpression(compiled));
            results.push_back(result.tag() == value::TypeTags::Date
                                  ? value::bitcastTo<int64_t>(result.value())
                                  : kNotADate);
        }
        return results;
    }

    std::vector<long long> truncateAsBlock(const std::vector<long long>& datesMillis) {
        value::HeterogeneousBlock block;
        value::HeterogeneousBlock bitset;
        for (auto dateMillis : datesMillis) {
            block.push_back(value::TypeTags::Date, value::bitcastFrom<int64_t>(dateMillis));
            bitset.push_back(makeBool(true));
        }
        _blockAccessor.reset(value::TypeTags::valueBlock,
                             value::bitcastFrom<value::ValueBlock*>(&block));
        _bitsetAccessor.reset(value::TypeTags::valueBlock,
                              value::bitcastFrom<value::ValueBlock*>(&bitset));

        const auto result = value::TagValueOwned::fromRaw(runCompiledExpression(_asBlock.get()));
        std::vector<long long> results(datesMillis.size(), kNotADate);
        if (result.tag() != value::TypeTags::valueBlock) {
            return results;
        }
        const auto extracted = value::bitcastTo<value::ValueBlock*>(result.value())->extract();
        if (extracted.count() != datesMillis.size()) {
            return results;
        }
        for (size_t i = 0; i < extracted.count(); ++i) {
            if (extracted.tags()[i] == value::TypeTags::Date) {
                results[i] = value::bitcastTo<int64_t>(extracted.vals()[i]);
            }
        }
        return results;
    }

    std::vector<long long> truncateWithTruncateDate(const DateTruncConfig& config,
                                                    const std::vector<long long>& datesMillis) {
        const auto zone = _timeZoneDatabase.getTimeZone(config.zoneName);
        const auto unit = parseTimeUnit(config.unit);
        const auto startOfWeek = parseDayOfWeek(config.startOfWeek);
        std::vector<long long> results;
        results.reserve(datesMillis.size());
        for (auto dateMillis : datesMillis) {
            results.push_back(truncateDate(Date_t::fromMillisSinceEpoch(dateMillis),
                                           unit,
                                           config.binSize,
                                           zone,
                                           startOfWeek)
                                  .toMillisSinceEpoch());
        }
        return results;
    }

    void compare(const DateTruncConfig& config,
                 const char* path,
                 const std::vector<long long>& datesMillis,
                 const std::vector<long long>& expected,
                 const std::vector<long long>& actual,
                 Mismatches* mismatches) {
        for (size_t i = 0; i < datesMillis.size(); ++i) {
            if (actual[i] == expected[i]) {
                continue;
            }
            ++mismatches->count;
            if (mismatches->first.empty()) {
                mismatches->first = str::stream()
                    << config.zoneName << " unit=" << config.unit << " binSize=" << config.binSize
                    << " startOfWeek=" << config.startOfWeek << " path=" << path
                    << " date=" << datesMillis[i] << " expected=" << expected[i]
                    << " actual=" << actual[i];
            }
        }
    }

    void compareEveryPathWithTruncateDate(const DateTruncConfig& config,
                                          const std::vector<long long>& datesMillis,
                                          Mismatches* mismatches) {
        const auto expected = truncateWithTruncateDate(config, datesMillis);
        use(config);
        compare(config,
                "one at a time",
                datesMillis,
                expected,
                truncateOneAtATime(_oneAtATime.get(), datesMillis),
                mismatches);
        const auto withConstantSettings = compileWithConstantSettings(config);
        compare(config,
                "one at a time with constant settings",
                datesMillis,
                expected,
                truncateOneAtATime(withConstantSettings.get(), datesMillis),
                mismatches);
        compare(config, "block", datesMillis, expected, truncateAsBlock(datesMillis), mismatches);
    }

    TimeZoneDatabase _timeZoneDatabase;

private:
    value::ViewOfValueAccessor _timezoneDBAccessor;
    value::ViewOfValueAccessor _dateAccessor;
    value::ViewOfValueAccessor _unitAccessor;
    value::ViewOfValueAccessor _binSizeAccessor;
    value::ViewOfValueAccessor _timezoneAccessor;
    value::ViewOfValueAccessor _startOfWeekAccessor;
    value::ViewOfValueAccessor _blockAccessor;
    value::ViewOfValueAccessor _bitsetAccessor;
    value::SlotId _dateSlot;
    value::SlotId _timezoneDBEnvSlot;
    std::optional<value::TagValueOwned> _unit;
    std::optional<value::TagValueOwned> _timezone;
    std::optional<value::TagValueOwned> _startOfWeek;
    std::unique_ptr<vm::CodeFragment> _oneAtATime;
    std::unique_ptr<vm::CodeFragment> _asBlock;
};

TEST_F(SBEDateTruncTimeZoneTest, EveryPathAgreesWithTruncateDateAroundClockChangesInHardZones) {
    const std::vector<DateTruncConfig> configs = {{"", "day", 1, "monday"},
                                                  {"", "day", 3, "monday"},
                                                  {"", "week", 1, "sunday"},
                                                  {"", "month", 1, "monday"},
                                                  {"", "year", 1, "monday"}};

    long long clockChanges = 0;
    Mismatches mismatches;
    for (const auto& zoneName : kHardZoneNames) {
        const auto changesMillis = clockChangesMillis(_timeZoneDatabase.getTimeZone(zoneName));
        ASSERT_FALSE(changesMillis.empty()) << zoneName;
        clockChanges += changesMillis.size();
        const auto datesMillis = repeatedDatesAround(changesMillis);
        for (auto config : configs) {
            config.zoneName = zoneName;
            compareEveryPathWithTruncateDate(config, datesMillis, &mismatches);
        }
    }
    ASSERT_EQ(mismatches.count, 0)
        << mismatches.first << "; clock changes checked " << clockChanges;
}

TEST_F(SBEDateTruncTimeZoneTest, EveryPathAgreesWithTruncateDateOnRepeatedDatesAcrossManyRanges) {
    constexpr long long kFirstMillis = 1262304000000LL;
    constexpr long long kStepMillis = 41 * kHourMillis + 7 * kMinuteMillis;
    constexpr int kNumDates = 1000;

    std::vector<long long> datesMillis;
    for (int pass = 0; pass < 2; ++pass) {
        for (int i = 0; i < kNumDates; ++i) {
            datesMillis.push_back(kFirstMillis + i * kStepMillis);
        }
    }
    for (int i = kNumDates; i-- > 0;) {
        datesMillis.push_back(kFirstMillis + i * kStepMillis + kHourMillis);
    }

    Mismatches mismatches;
    for (const char* zoneName : {"UTC", "+05:30", "America/New_York"}) {
        for (const char* unit : {"day", "week", "month"}) {
            compareEveryPathWithTruncateDate(
                {zoneName, unit, 1, "sunday"}, datesMillis, &mismatches);
        }
    }
    ASSERT_EQ(mismatches.count, 0) << mismatches.first;
}

TEST_F(SBEDateTruncTimeZoneTest, ConstantSettingsCompileToDateTruncImm) {
    const auto compiled = compileWithConstantSettings({"America/Havana", "week", 2, "friday"});
    std::ostringstream instructions;
    vm::CodeFragmentPrinter(vm::CodeFragment::PrintFormat::Stable).print(instructions, *compiled);
    ASSERT_STRING_CONTAINS(instructions.str(), "dateTruncImm");
}

}  // namespace
}  // namespace mongo::sbe
