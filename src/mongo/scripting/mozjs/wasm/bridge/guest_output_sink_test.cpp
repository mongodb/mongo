// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/scripting/mozjs/wasm/bridge/guest_output_sink.h"

#include "mongo/bson/bsonobj.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/concurrency/thread_name.h"
#include "mongo/util/fail_point.h"

#include <string>
#include <string_view>
#include <vector>

namespace mongo::mozjs::wasm {
namespace {

using Stream = GuestOutputSink::Stream;

constexpr int kPrintId = 20162;
constexpr int kPrintSuppressedId = 13604400;
constexpr int kGuestOutputId = 13635700;
constexpr int kGuestOutputSuppressedId = 13635701;
constexpr int kGuestOutputErrorId = 13635702;

// Verbatim guest records, as written by the guest's logv2 console sink.
constexpr std::string_view kPrintLine =
    R"({"t":{"$date":"2026-11-10T21:24:23.822+00:00"},"s":"I",  "c":"-",        "id":20162,   )"
    R"("ctx":"thread1","msg":"{jsPrint}","attr":{"jsPrint":"PROBE_STDOUT"},)"
    R"("tags":["plainShellOutput"]})"
    "\n";
constexpr std::string_view kPrintSuppressedLine =
    R"({"t":{"$date":"2026-11-10T21:24:23.912+00:00"},"s":"W",  "c":"-",        "id":13604400,)"
    R"("ctx":"thread1","msg":"Suppressing further JavaScript print() output for this scope",)"
    R"("attr":{"limitBytes":65536}})"
    "\n";

std::string printLine(std::string_view text) {
    return std::string(R"({"t":{"$date":"2026-11-10T21:24:23.822+00:00"},"s":"I","c":"-",)") +
        R"("id":20162,"ctx":"thread1","msg":"{jsPrint}","attr":{"jsPrint":")" + std::string(text) +
        R"("},"tags":["plainShellOutput"]})" + "\n";
}

// A print record the guest's logv2 truncated, carrying its own truncation report.
std::string truncatedPrintLine(std::string_view text, std::string_view report) {
    return std::string(R"({"t":{"$date":"2026-11-10T21:24:23.910+00:00"},"s":"I","c":"-",)") +
        R"("id":20162,"ctx":"thread1","msg":"{jsPrint}","attr":{"jsPrint":")" + std::string(text) +
        R"("},"truncated":)" + std::string(report) + R"(,"tags":["plainShellOutput"]})" + "\n";
}

class GuestOutputSinkTest : public unittest::Test {
protected:
    std::vector<BSONObj> recordsWithId(int id) const {
        std::vector<BSONObj> out;
        for (auto&& obj : _logs.getBSON()) {
            if (obj["id"].numberInt() == id) {
                out.push_back(obj.getOwned());
            }
        }
        return out;
    }

    void write(std::string_view bytes, Stream stream = Stream::kStdout) {
        _sink.write(stream, bytes);
    }

    GuestOutputSink _sink;
    unittest::LogCaptureGuard _logs;
};

TEST_F(GuestOutputSinkTest, PrintRecordReemittedWithLegacyShape) {
    write(kPrintLine);

    auto records = recordsWithId(kPrintId);
    ASSERT_EQ(records.size(), 1u);
    ASSERT_EQ(records[0]["s"].str(), "I");
    ASSERT_EQ(records[0]["c"].str(), "-");
    ASSERT_EQ(records[0]["msg"].str(), "{jsPrint}");
    ASSERT_BSONOBJ_EQ(records[0]["attr"].Obj(), BSON("jsPrint" << "PROBE_STDOUT"));
    ASSERT_BSONOBJ_EQ(records[0]["tags"].Obj(), BSON_ARRAY("plainShellOutput"));
    // The host supplies the thread name. It may itself be "thread1" (e.g. on Windows test runners),
    // so compare against it rather than against the guest's value.
    ASSERT_EQ(records[0]["ctx"].str(), getThreadName());
    ASSERT_TRUE(recordsWithId(kGuestOutputId).empty());
}

TEST_F(GuestOutputSinkTest, PrintSuppressionNoticeReemittedWithLegacyShape) {
    write(kPrintSuppressedLine);

    auto records = recordsWithId(kPrintSuppressedId);
    ASSERT_EQ(records.size(), 1u);
    ASSERT_EQ(records[0]["s"].str(), "W");
    ASSERT_EQ(records[0]["c"].str(), "-");
    ASSERT_EQ(records[0]["msg"].str(),
              "Suppressing further JavaScript print() output for this scope");
    ASSERT_EQ(records[0]["attr"]["limitBytes"].numberLong(), 65536);
    ASSERT_FALSE(records[0].hasField("tags"));
}

TEST_F(GuestOutputSinkTest, TruncatedPrintKeepsOriginalSize) {
    const std::string kept(10 * 1024, 'y');
    write(truncatedPrintLine(kept, R"({"jsPrint":{"type":"string","size":65536}})"));

    auto records = recordsWithId(kPrintId);
    ASSERT_EQ(records.size(), 1u);
    ASSERT_BSONOBJ_EQ(records[0]["attr"].Obj(),
                      BSON("jsPrint" << kept << "jsPrintOriginalSize" << 65536LL));
    ASSERT_TRUE(recordsWithId(kGuestOutputId).empty());
}

// The size is only checked for consistency with the kept text, not capped: it is a number we log,
// and an implausibly large one cannot harm the host.
TEST_F(GuestOutputSinkTest, TruncatedPrintSizeNotCapped) {
    write(truncatedPrintLine("abc", R"({"jsPrint":{"type":"string","size":1099511627776}})"));

    auto records = recordsWithId(kPrintId);
    ASSERT_EQ(records.size(), 1u);
    ASSERT_EQ(records[0]["attr"]["jsPrintOriginalSize"].numberLong(), 1099511627776LL);
    ASSERT_TRUE(recordsWithId(kGuestOutputId).empty());
}

// Only jsPrint.size is read, so a future logv2 report with more or reordered fields still works.
TEST_F(GuestOutputSinkTest, TruncationReportOnlyNeedsSize) {
    const std::vector<std::string> reports = {
        R"({"jsPrint":{"size":65536,"type":"string"}})",
        R"({"jsPrint":{"type":"string","size":65536,"extra":1}})",
        R"({"jsPrint":{"type":"string","size":65536},"other":{"type":"string","size":65536}})",
        R"({"jsPrint":{"size":65536}})",
    };
    for (const auto& report : reports) {
        write(truncatedPrintLine("abc", report));
    }

    auto records = recordsWithId(kPrintId);
    ASSERT_EQ(records.size(), reports.size());
    for (const auto& record : records) {
        ASSERT_BSONOBJ_EQ(record["attr"].Obj(),
                          BSON("jsPrint" << "abc" << "jsPrintOriginalSize" << 65536LL));
    }
    ASSERT_TRUE(recordsWithId(kGuestOutputId).empty());
}

TEST_F(GuestOutputSinkTest, MalformedTruncationReportFallsBack) {
    const std::vector<std::string> reports = {
        R"("jsPrint")",
        R"({"other":{"type":"string","size":65536}})",
        R"({"jsPrint":"65536"})",
        R"({"jsPrint":{"type":"string","size":"65536"}})",
        R"({"jsPrint":{"type":"string","size":65536.5}})",
        R"({"jsPrint":{"type":"string"}})",
        // Not larger than what was kept, so nothing was cut.
        R"({"jsPrint":{"type":"string","size":3}})",
        R"({"jsPrint":{"type":"string","size":-1}})",
    };
    for (const auto& report : reports) {
        write(truncatedPrintLine("abc", report));
    }

    ASSERT_TRUE(recordsWithId(kPrintId).empty());
    ASSERT_EQ(recordsWithId(kGuestOutputId).size(), reports.size());
}

TEST_F(GuestOutputSinkTest, RecordSplitAcrossWrites) {
    const std::string line = printLine(std::string(5000, 'z'));
    for (size_t i = 0; i < line.size(); i += 100) {
        write(std::string_view(line).substr(i, 100));
    }

    auto records = recordsWithId(kPrintId);
    ASSERT_EQ(records.size(), 1u);
    ASSERT_EQ(records[0]["attr"]["jsPrint"].str(), std::string(5000, 'z'));
}

TEST_F(GuestOutputSinkTest, MultipleLinesPerWrite) {
    write(printLine("first") + printLine("second"));

    auto records = recordsWithId(kPrintId);
    ASSERT_EQ(records.size(), 2u);
    ASSERT_EQ(records[0]["attr"]["jsPrint"].str(), "first");
    ASSERT_EQ(records[1]["attr"]["jsPrint"].str(), "second");
}

TEST_F(GuestOutputSinkTest, BlankLinesIgnored) {
    write("\n\n" + printLine("after blank lines") + "\n");

    ASSERT_EQ(recordsWithId(kPrintId).size(), 1u);
    ASSERT_TRUE(recordsWithId(kGuestOutputId).empty());
}

TEST_F(GuestOutputSinkTest, UnparseableLineFallsBack) {
    write("not json\n");
    write("{\"id\":20162,\"attr\":{\"jsPrint\":\"unterminated\n");

    auto records = recordsWithId(kGuestOutputId);
    ASSERT_EQ(records.size(), 2u);
    ASSERT_EQ(records[0]["s"].str(), "I");
    ASSERT_EQ(records[0]["attr"]["stream"].str(), "stdout");
    ASSERT_EQ(records[0]["attr"]["line"].str(), "not json");
    ASSERT_EQ(records[1]["attr"]["line"].str(),
              "{\"id\":20162,\"attr\":{\"jsPrint\":\"unterminated");
    ASSERT_TRUE(recordsWithId(kPrintId).empty());
}

TEST_F(GuestOutputSinkTest, TrailingBytesAfterRecordFallBack) {
    const std::string record = R"({"id":20162,"attr":{"jsPrint":"x"}})";
    const std::vector<std::string> lines = {record + "junk", record + " junk", record + record};
    for (const auto& line : lines) {
        write(line + "\n");
    }

    ASSERT_TRUE(recordsWithId(kPrintId).empty());
    auto records = recordsWithId(kGuestOutputId);
    ASSERT_EQ(records.size(), lines.size());
    for (size_t i = 0; i < lines.size(); i++) {
        ASSERT_EQ(records[i]["attr"]["line"].str(), lines[i]);
    }
}

// The sink does not sanitize: invalid UTF-8 and NUL bytes reach the host log unchanged.
TEST_F(GuestOutputSinkTest, InvalidUtf8AndNulBytesPassedThrough) {
    const std::string invalidUtf8 = "bad \xff\xfe utf8";
    const std::string withNul("before\0after", 12);
    write(printLine(invalidUtf8));
    write(printLine("before\\u0000after"));
    write(invalidUtf8 + "\n");
    write(withNul + "\n", Stream::kStderr);

    auto prints = recordsWithId(kPrintId);
    ASSERT_EQ(prints.size(), 2u);
    ASSERT_EQ(prints[0]["attr"]["jsPrint"].str(), invalidUtf8);
    ASSERT_EQ(prints[1]["attr"]["jsPrint"].str(), withNul);
    auto raw = recordsWithId(kGuestOutputId);
    ASSERT_EQ(raw.size(), 2u);
    ASSERT_EQ(raw[0]["attr"]["line"].str(), invalidUtf8);
    ASSERT_EQ(raw[1]["attr"]["line"].str(), withNul);
}

TEST_F(GuestOutputSinkTest, UnknownIdFallsBack) {
    const std::string line =
        R"({"t":{"$date":"2026-11-10T21:24:23.822+00:00"},"s":"I","c":"ACCESS","id":20250,)"
        R"("ctx":"conn1","msg":"Authentication succeeded","attr":{"user":"admin"}})";
    write(line + "\n");

    ASSERT_TRUE(recordsWithId(20250).empty());
    auto records = recordsWithId(kGuestOutputId);
    ASSERT_EQ(records.size(), 1u);
    ASSERT_EQ(records[0]["c"].str(), "QUERY");
    ASSERT_EQ(records[0]["attr"]["line"].str(), line);
}

TEST_F(GuestOutputSinkTest, GuestSuppliedSeverityComponentAndMessageIgnored) {
    write(R"({"s":"F","c":"ACCESS","id":20162,"ctx":"conn999","msg":"Fatal assertion",)"
          R"("attr":{"jsPrint":"from guest"},"tags":["startupWarnings"]})"
          "\n");

    auto records = recordsWithId(kPrintId);
    ASSERT_EQ(records.size(), 1u);
    ASSERT_EQ(records[0]["s"].str(), "I");
    ASSERT_EQ(records[0]["c"].str(), "-");
    ASSERT_EQ(records[0]["msg"].str(), "{jsPrint}");
    ASSERT_BSONOBJ_EQ(records[0]["tags"].Obj(), BSON_ARRAY("plainShellOutput"));
    ASSERT_EQ(records[0]["ctx"].str(), getThreadName());
}

TEST_F(GuestOutputSinkTest, KnownIdWithUnexpectedAttributesFallsBack) {
    write(R"({"id":20162,"attr":{"jsPrint":"x","extra":1}})"
          "\n");
    write(R"({"id":20162,"attr":{"jsPrint":7}})"
          "\n");
    write(R"({"id":20162})"
          "\n");
    write(R"({"id":13604400,"attr":{"limitBytes":"big"}})"
          "\n");
    write(R"({"id":20162.5,"attr":{"jsPrint":"x"}})"
          "\n");

    ASSERT_TRUE(recordsWithId(kPrintId).empty());
    ASSERT_TRUE(recordsWithId(kPrintSuppressedId).empty());
    ASSERT_EQ(recordsWithId(kGuestOutputId).size(), 5u);
}

TEST_F(GuestOutputSinkTest, StderrAlwaysFallsBack) {
    write(kPrintLine, Stream::kStderr);
    write("Assertion failure: something, at file.cpp:1\n", Stream::kStderr);

    ASSERT_TRUE(recordsWithId(kPrintId).empty());
    auto records = recordsWithId(kGuestOutputId);
    ASSERT_EQ(records.size(), 2u);
    ASSERT_EQ(records[0]["attr"]["stream"].str(), "stderr");
    ASSERT_EQ(records[1]["attr"]["line"].str(), "Assertion failure: something, at file.cpp:1");
}

TEST_F(GuestOutputSinkTest, StreamSwitchEndsPartialLine) {
    write("partial out");
    write("err line\n", Stream::kStderr);
    write("\n");

    auto records = recordsWithId(kGuestOutputId);
    ASSERT_EQ(records.size(), 2u);
    ASSERT_EQ(records[0]["attr"]["stream"].str(), "stdout");
    ASSERT_EQ(records[0]["attr"]["line"].str(), "partial out");
    ASSERT_EQ(records[1]["attr"]["stream"].str(), "stderr");
    ASSERT_EQ(records[1]["attr"]["line"].str(), "err line");
}

// The call budget is the only bound on a line; the host's log formatter truncates long attributes.
TEST_F(GuestOutputSinkTest, LongLineWithinCallBudgetLoggedWhole) {
    _sink.beginCall();
    const std::string text(GuestOutputSink::kCallByteBudget / 2, 'a');
    write(printLine(text));

    auto records = recordsWithId(kPrintId);
    ASSERT_EQ(records.size(), 1u);
    ASSERT_TRUE(recordsWithId(kGuestOutputId).empty());
}

TEST_F(GuestOutputSinkTest, LineOverCallBudgetDropped) {
    _sink.beginCall();
    const std::string chunk(4096, 'a');
    for (size_t written = 0; written <= GuestOutputSink::kCallByteBudget; written += chunk.size()) {
        write(chunk);
    }
    write("\n");
    _sink.flush();

    ASSERT_TRUE(recordsWithId(kGuestOutputId).empty());
    ASSERT_EQ(recordsWithId(kGuestOutputSuppressedId).size(), 1u);
}

TEST_F(GuestOutputSinkTest, CallBudgetSuppressesRestOfCall) {
    _sink.beginCall();
    const std::string line = printLine(std::string(1000, 'q'));
    const size_t numLines = 2 * GuestOutputSink::kCallByteBudget / line.size();
    for (size_t i = 0; i < numLines; i++) {
        write(line);
    }
    write("unparseable after budget\n", Stream::kStderr);
    _sink.flush();

    const size_t emitted = recordsWithId(kPrintId).size();
    ASSERT_GT(emitted, 0u);
    ASSERT_LTE(emitted * line.size(), GuestOutputSink::kCallByteBudget);
    ASSERT_TRUE(recordsWithId(kGuestOutputId).empty());
    auto notices = recordsWithId(kGuestOutputSuppressedId);
    ASSERT_EQ(notices.size(), 1u);
    ASSERT_EQ(notices[0]["s"].str(), "W");
    ASSERT_EQ(notices[0]["attr"]["limitBytes"].numberLong(),
              static_cast<long long>(GuestOutputSink::kCallByteBudget));

    // The next call gets a fresh budget.
    _sink.beginCall();
    write(printLine("next call"));
    _sink.flush();
    auto records = recordsWithId(kPrintId);
    ASSERT_EQ(records.size(), emitted + 1);
    ASSERT_EQ(records.back()["attr"]["jsPrint"].str(), "next call");
    ASSERT_EQ(recordsWithId(kGuestOutputSuppressedId).size(), 1u);
}

TEST_F(GuestOutputSinkTest, TrailingPartialLineFlushed) {
    const std::string line = printLine("no newline");
    write(std::string_view(line).substr(0, line.size() - 1));
    ASSERT_TRUE(recordsWithId(kPrintId).empty());

    _sink.flush();
    ASSERT_EQ(recordsWithId(kPrintId).size(), 1u);

    _sink.flush();
    ASSERT_EQ(recordsWithId(kPrintId).size(), 1u);
}

TEST_F(GuestOutputSinkTest, CallScopeFlushesOnExit) {
    {
        GuestOutputSink::CallScope call(_sink);
        write("partial");
    }
    auto records = recordsWithId(kGuestOutputId);
    ASSERT_EQ(records.size(), 1u);
    ASSERT_EQ(records[0]["attr"]["line"].str(), "partial");
}

TEST_F(GuestOutputSinkTest, CallbacksReportFullLength) {
    const std::string line = printLine("via callback");
    ASSERT_EQ(GuestOutputSink::stdoutCallback(
                  &_sink, reinterpret_cast<const unsigned char*>(line.data()), line.size()),
              static_cast<ptrdiff_t>(line.size()));
    const std::string err = "stderr via callback\n";
    ASSERT_EQ(GuestOutputSink::stderrCallback(
                  &_sink, reinterpret_cast<const unsigned char*>(err.data()), err.size()),
              static_cast<ptrdiff_t>(err.size()));
    ASSERT_EQ(GuestOutputSink::stdoutCallback(&_sink, nullptr, 0), 0);

    ASSERT_EQ(recordsWithId(kPrintId).size(), 1u);
    auto records = recordsWithId(kGuestOutputId);
    ASSERT_EQ(records.size(), 1u);
    ASSERT_EQ(records[0]["attr"]["stream"].str(), "stderr");
}

TEST_F(GuestOutputSinkTest, CallbackErrorDropsRestOfCall) {
    _sink.beginCall();
    write("partial ");
    {
        FailPointEnableBlock fp("guestOutputSinkFailEmit");
        const std::string line = printLine("fails");
        ASSERT_EQ(GuestOutputSink::stdoutCallback(
                      &_sink, reinterpret_cast<const unsigned char*>(line.data()), line.size()),
                  static_cast<ptrdiff_t>(line.size()));
    }
    write(printLine("after error"));
    write("trailing", Stream::kStderr);
    _sink.flush();

    ASSERT_TRUE(recordsWithId(kPrintId).empty());
    ASSERT_TRUE(recordsWithId(kGuestOutputId).empty());
    auto warnings = recordsWithId(kGuestOutputErrorId);
    ASSERT_EQ(warnings.size(), 1u);
    ASSERT_EQ(warnings[0]["s"].str(), "W");
    ASSERT_EQ(warnings[0]["attr"]["error"]["codeName"].str(), "InternalError");

    // The next call is unaffected.
    _sink.beginCall();
    write(printLine("next call"));
    auto records = recordsWithId(kPrintId);
    ASSERT_EQ(records.size(), 1u);
    ASSERT_EQ(records[0]["attr"]["jsPrint"].str(), "next call");
}

TEST_F(GuestOutputSinkTest, FlushErrorDoesNotThrow) {
    _sink.beginCall();
    write("partial");
    {
        FailPointEnableBlock fp("guestOutputSinkFailEmit");
        _sink.flush();
    }
    _sink.flush();

    ASSERT_TRUE(recordsWithId(kGuestOutputId).empty());
    ASSERT_EQ(recordsWithId(kGuestOutputErrorId).size(), 1u);
}

}  // namespace
}  // namespace mongo::mozjs::wasm
