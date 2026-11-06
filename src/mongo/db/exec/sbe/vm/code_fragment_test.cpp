// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0
#include "mongo/db/exec/sbe/vm/code_fragment.h"

#include "mongo/db/exec/sbe/expressions/runtime_environment.h"
#include "mongo/db/exec/sbe/values/slot.h"
#include "mongo/db/exec/sbe/values/value.h"
#include "mongo/db/exec/sbe/vm/vm.h"
#include "mongo/db/exec/sbe/vm/vm_instruction.h"
#include "mongo/unittest/death_test.h"
#include "mongo/unittest/unittest.h"

#include <limits>

namespace mongo {
using namespace std::literals::string_view_literals;
/**
 * These tests are for CodeFragment::appendAccessVal.  In particular, testing that the
 * values of the SlotAccessors being appended are passed through and deserialized correctly.
 */
TEST(CodeFragmentTest, TestPushEnvAccessorVal) {
    sbe::vm::CodeFragment fragment;
    sbe::RuntimeEnvironment env;
    sbe::value::TypeTags testTag = sbe::value::TypeTags::Boolean;
    sbe::value::Value testValue = 192;
    sbe::value::SlotIdGenerator incrementingGenerator;
    env.registerSlot(testTag, testValue, true, &incrementingGenerator);
    sbe::RuntimeEnvironment::Accessor accessor(&env, 0);
    fragment.appendAccessVal(&accessor);
    sbe::vm::ByteCode vm;
    auto res = vm.run(&fragment);
    ASSERT(!res.owned());
    ASSERT(res.tag() == testTag);
    ASSERT(res.value() == testValue);
}
TEST(CodeFragmentTest, TestPushOwnedAccessorVal) {
    sbe::vm::CodeFragment fragment;
    sbe::value::OwnedValueAccessor accessor;
    sbe::value::TypeTags testTag = sbe::value::TypeTags::Boolean;
    sbe::value::Value testValue = 192;
    accessor.reset(testTag, testValue);
    fragment.appendAccessVal(&accessor);
    sbe::vm::ByteCode vm;
    auto res = vm.run(&fragment);
    ASSERT(!res.owned());
    ASSERT(res.tag() == testTag);
    ASSERT(res.value() == testValue);
}

DEATH_TEST(SBEVMBytecodeValidationDeathTest,
           InvalidOpcodeTriggersUnreachable,
           "SBE lastInstruction VM opcode") {
    constexpr uint8_t kInvalidOpcode = static_cast<uint8_t>(sbe::vm::Instruction::lastInstruction);
    sbe::vm::CodeFragment code;
    code.instrs().resize(1, kInvalidOpcode);
    sbe::vm::ByteCode interpreter;
    interpreter.run(&code);
}

TEST(CodeFragmentTest, AggCollMinMalformedCollation) {
    auto [accTag, accVal] = sbe::value::makeNewString("accumulate me"sv);
    sbe::value::OwnedValueAccessor accAccessor;
    accAccessor.reset(accTag, accVal);

    sbe::vm::CodeFragment fragment;
    fragment.appendMoveVal(&accAccessor);
    fragment.appendConstVal(sbe::value::TypeTags::Nothing, sbe::value::Value{0});
    sbe::value::TagValueOwned field{sbe::value::makeNewString("fieldName"sv)};
    fragment.appendConstVal(field.tag(), field.value());
    fragment.appendCollMin();

    sbe::vm::ByteCode vm;
    auto res = vm.run(&fragment);

    ASSERT(res.owned());
    ASSERT(sbe::value::isString(res.tag()));
    ASSERT_EQ(sbe::value::getStringView(res.tag(), res.value()), "accumulate me"sv);
}

TEST(CodeFragmentTest, AggCollMaxMalformedCollation) {
    auto [accTag, accVal] = sbe::value::makeNewString("accumulate me"sv);
    sbe::value::OwnedValueAccessor accAccessor;
    accAccessor.reset(accTag, accVal);

    sbe::vm::CodeFragment fragment;
    fragment.appendMoveVal(&accAccessor);
    fragment.appendConstVal(sbe::value::TypeTags::Nothing, sbe::value::Value{0});
    sbe::value::TagValueOwned field{sbe::value::makeNewString("fieldName"sv)};
    fragment.appendConstVal(field.tag(), field.value());
    fragment.appendCollMax();

    sbe::vm::ByteCode vm;
    auto res = vm.run(&fragment);

    ASSERT(res.owned());
    ASSERT(sbe::value::isString(res.tag()));
    ASSERT_EQ(sbe::value::getStringView(res.tag(), res.value()), "accumulate me"sv);
}

DEATH_TEST(SBEVMBytecodeValidationDeathTest,
           JmpOobReadPastInstrsEnd,
           "SBE VM bytecode pointer should not exceed bytecode end") {
    sbe::vm::CodeFragment code;
    auto& instrs = code.instrs();
    constexpr size_t kJmpSize = sizeof(sbe::vm::Instruction) + sizeof(int);
    instrs.resize(kJmpSize, 0);
    sbe::vm::Instruction jmpInstr;
    jmpInstr.tag = sbe::vm::Instruction::jmp;
    sbe::vm::writeToMemory(instrs.data(), jmpInstr);
    int jumpOffset = 1;
    sbe::vm::writeToMemory(instrs.data() + sizeof(sbe::vm::Instruction), jumpOffset);
    sbe::vm::ByteCode interpreter;
    interpreter.run(&code);
}

namespace {
using sbe::vm::AggMultiElems;

// Builds the accumulator state array that 'updateAndCheckMemUsage()' updates in place. Only the
// memory usage and memory limit slots are meaningful, the others are placeholders.
sbe::value::Array makeAggMultiState(int32_t memUsage, int32_t memLimit) {
    sbe::value::Array state;
    for (size_t i = 0; i < static_cast<size_t>(AggMultiElems::kSizeOfArray); ++i) {
        state.push_back_raw(sbe::value::TypeTags::NumberInt32, sbe::value::bitcastFrom<int32_t>(0));
    }
    state.setAt(static_cast<size_t>(AggMultiElems::kMemUsage),
                sbe::value::TypeTags::NumberInt32,
                sbe::value::bitcastFrom<int32_t>(memUsage));
    state.setAt(static_cast<size_t>(AggMultiElems::kMemLimit),
                sbe::value::TypeTags::NumberInt32,
                sbe::value::bitcastFrom<int32_t>(memLimit));
    return state;
}

int32_t storedMemUsage(const sbe::value::Array& state) {
    auto memUsage = state.getAt(static_cast<size_t>(AggMultiElems::kMemUsage));
    ASSERT(memUsage.tag == sbe::value::TypeTags::NumberInt32);
    return sbe::value::bitcastTo<int32_t>(memUsage.value);
}
}  // namespace

// The delta is an int64_t and may not be representable as an int32_t. Narrowing it would wrap it to
// a small or negative number that passes the limit check.
TEST(UpdateAndCheckMemUsageTest, DeltaAboveInt32MaxExceedsLimit) {
    constexpr int32_t kLimit = std::numeric_limits<int32_t>::max();
    constexpr int32_t kInitialUsage = 7;
    auto state = makeAggMultiState(kInitialUsage, kLimit);

    // Just above INT32_MAX: narrowed to 32 bits this is INT32_MIN.
    const int64_t justAboveInt32Max = int64_t{std::numeric_limits<int32_t>::max()} + 1;
    ASSERT_THROWS_CODE(
        sbe::vm::updateAndCheckMemUsage(&state, kInitialUsage, justAboveInt32Max, kLimit),
        DBException,
        ErrorCodes::ExceededMemoryLimit);
    ASSERT_EQ(storedMemUsage(state), kInitialUsage);

    // Narrowed to 32 bits this is 10, which is far below the limit.
    const int64_t wrapsToSmall = (int64_t{1} << 32) + 10;
    ASSERT_THROWS_CODE(sbe::vm::updateAndCheckMemUsage(&state, kInitialUsage, wrapsToSmall, kLimit),
                       DBException,
                       ErrorCodes::ExceededMemoryLimit);
    ASSERT_EQ(storedMemUsage(state), kInitialUsage);
}

// Both operands fit in an int32_t but their sum does not, so the addition itself has to be done in
// 64 bits.
TEST(UpdateAndCheckMemUsageTest, SumAboveInt32MaxExceedsLimit) {
    constexpr int32_t kLimit = std::numeric_limits<int32_t>::max();
    constexpr int32_t kInitialUsage = std::numeric_limits<int32_t>::max() - 10;
    auto state = makeAggMultiState(kInitialUsage, kLimit);

    // In 32-bit arithmetic this wraps to a negative number.
    ASSERT_THROWS_CODE(sbe::vm::updateAndCheckMemUsage(&state, kInitialUsage, 100, kLimit),
                       DBException,
                       ErrorCodes::ExceededMemoryLimit);
    ASSERT_EQ(storedMemUsage(state), kInitialUsage);

    // A sum that stays below the limit is stored and returned unchanged.
    const int32_t updated = sbe::vm::updateAndCheckMemUsage(&state, kInitialUsage, 5, kLimit);
    ASSERT_EQ(updated, kInitialUsage + 5);
    ASSERT_EQ(storedMemUsage(state), kInitialUsage + 5);
}

// Replacing an element reports a negative delta, which has to lower the stored usage.
TEST(UpdateAndCheckMemUsageTest, NegativeDeltaLowersUsage) {
    constexpr int32_t kLimit = 10'000;
    auto state = makeAggMultiState(1'000, kLimit);

    const int32_t updated = sbe::vm::updateAndCheckMemUsage(&state, 1'000, -400, kLimit);
    ASSERT_EQ(updated, 600);
    ASSERT_EQ(storedMemUsage(state), 600);
}

// A negative delta that brings a usage near INT32_MAX back down must not be rejected by the limit
// check or corrupted on the way in.
TEST(UpdateAndCheckMemUsageTest, NegativeDeltaFromLargeUsage) {
    constexpr int32_t kLimit = std::numeric_limits<int32_t>::max();
    constexpr int32_t kInitialUsage = std::numeric_limits<int32_t>::max() - 1;
    auto state = makeAggMultiState(kInitialUsage, kLimit);

    const int32_t updated = sbe::vm::updateAndCheckMemUsage(&state, kInitialUsage, -1'000, kLimit);
    ASSERT_EQ(updated, kInitialUsage - 1'000);
    ASSERT_EQ(storedMemUsage(state), kInitialUsage - 1'000);
}

}  // namespace mongo
