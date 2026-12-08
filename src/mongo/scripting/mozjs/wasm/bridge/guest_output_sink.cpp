// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/scripting/mozjs/wasm/bridge/guest_output_sink.h"

#include "mongo/bson/bsonobj.h"
#include "mongo/bson/json.h"
#include "mongo/logv2/attribute_storage.h"
#include "mongo/logv2/log.h"
#include "mongo/logv2/log_detail.h"
#include "mongo/logv2/log_options.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/fail_point.h"

#include <absl/strings/str_split.h>
#include <boost/optional/optional.hpp>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kQuery

namespace mongo::mozjs::wasm {

MONGO_FAIL_POINT_DEFINE(guestOutputSinkFailEmit);

namespace {

// Known guest records, re-logged under their own id to match what the legacy engine logs on the
// host (mongo/scripting/mozjs/common/global.cpp). Other lines are logged as raw guest output.
constexpr int32_t kPrintLogId = 20162;
constexpr int32_t kPrintSuppressedLogId = 13604400;

// Re-logs one guest record. Everything but the attribute value is fixed here; the guest's own
// severity, component, message, tags, thread name and timestamp are ignored.
void logGuestRecord(int32_t id,
                    const logv2::LogSeverity& severity,
                    logv2::LogTag tag,
                    std::string_view msg,
                    const logv2::DynamicAttributes& attrs) {
    // The legacy engine logs these under the default component.
    auto options = logv2::LogOptions::ensureValidComponent(
        logv2::LogOptions(tag, logv2::LogTruncation::Enabled), logv2::LogComponent::kDefault);
    logv2::detail::doLogImpl(id, severity, options, msg, logv2::TypeErasedAttributeStorage(attrs));
}

// Returns N from the guest's report {"jsPrint":{"type":"string","size":N}} if it is an integer
// above the kept size. Other fields and their order are ignored: N is untrusted and only logged.
boost::optional<long long> guestPrintOriginalSize(const BSONElement& truncated, size_t keptBytes) {
    if (truncated.type() != BSONType::object) {
        return boost::none;
    }
    const BSONElement size = truncated.Obj().getObjectField("jsPrint")["size"];
    if (size.type() != BSONType::numberInt && size.type() != BSONType::numberLong) {
        return boost::none;
    }
    const long long originalSize = size.numberLong();
    if (originalSize <= static_cast<long long>(keptBytes)) {
        return boost::none;
    }
    return originalSize;
}

std::string_view streamName(GuestOutputSink::Stream stream) {
    return stream == GuestOutputSink::Stream::kStdout ? "stdout" : "stderr";
}

}  // namespace

ptrdiff_t GuestOutputSink::stdoutCallback(void* data,
                                          const unsigned char* bytes,
                                          size_t len) noexcept {
    return static_cast<GuestOutputSink*>(data)->_writeFromGuest(Stream::kStdout, bytes, len);
}

ptrdiff_t GuestOutputSink::stderrCallback(void* data,
                                          const unsigned char* bytes,
                                          size_t len) noexcept {
    return static_cast<GuestOutputSink*>(data)->_writeFromGuest(Stream::kStderr, bytes, len);
}

ptrdiff_t GuestOutputSink::_writeFromGuest(Stream stream, const unsigned char* bytes, size_t len) {
    // wasmtime may pass (nullptr, 0), which must not reach the string_view constructor.
    if (len == 0) {
        return 0;
    }
    try {
        write(stream, std::string_view(reinterpret_cast<const char*>(bytes), len));
    } catch (...) {
        _dropCallOutputOnException();
    }
    return static_cast<ptrdiff_t>(len);
}

void GuestOutputSink::beginCall() {
    _callBytes = 0;
    _suppressed = false;
}

void GuestOutputSink::flush() {
    try {
        _flushLine();
    } catch (...) {
        _dropCallOutputOnException();
    }
}

void GuestOutputSink::_flushLine() {
    if (!_buf.empty()) {
        _emitLine(_bufStream, _buf);
    }
    _buf.clear();
}

void GuestOutputSink::_dropCallOutputOnException() {
    // The buffer is discarded, not logged: it may hold already-logged lines or a fragment. Logging
    // is usually what failed, so the rest of the call is dropped rather than retried on each write.
    _buf.clear();
    _suppressed = true;
    try {
        LOGV2_WARNING(13635702,
                      "Dropping further JavaScript engine guest output for this guest call",
                      "error"_attr = exceptionToStatus());
    } catch (...) {
        // LOGV2 can throw (e.g. the same error that brought us here); it must not escape.
    }
}

void GuestOutputSink::write(Stream stream, std::string_view bytes) {
    if (_suppressed || bytes.empty()) {
        return;
    }
    _callBytes += bytes.size();
    if (_callBytes > kCallByteBudget) {
        _suppressed = true;
        _buf.clear();
        LOGV2_WARNING(13635701,
                      "Suppressing further JavaScript engine guest output for this guest call",
                      "limitBytes"_attr = kCallByteBudget);
        return;
    }

    // Keep each stream's lines intact if the guest interleaves partial writes to both.
    if (stream != _bufStream) {
        _flushLine();
        _bufStream = stream;
    }

    _buf.append(bytes);
    const size_t lastNewline = _buf.rfind('\n');
    if (lastNewline == std::string::npos) {
        return;
    }
    for (std::string_view line :
         absl::StrSplit(std::string_view(_buf).substr(0, lastNewline), '\n', absl::SkipEmpty())) {
        _emitLine(stream, line);
    }
    _buf.erase(0, lastNewline + 1);
}

void GuestOutputSink::_emitLine(Stream stream, std::string_view line) {
    if (MONGO_unlikely(guestOutputSinkFailEmit.shouldFail())) {
        uasserted(ErrorCodes::InternalError, "guestOutputSinkFailEmit failpoint");
    }
    if (stream == Stream::kStdout && _tryEmitKnownRecord(line)) {
        return;
    }
    // Raw guest output: every line that is not a known record, e.g. all of stderr. It is logged as
    // one opaque string, so the guest cannot forge host log fields.
    LOGV2(13635700,
          "JavaScript engine guest output",
          "stream"_attr = streamName(stream),
          "line"_attr = line);
}

// Re-logs a line from the guest's logv2 (one JSON record per stdout line) if it is a known record,
// taking only attribute values from the guest. Returns false for any other line.
bool GuestOutputSink::_tryEmitKnownRecord(std::string_view line) {
    if (line.front() != '{') {
        return false;
    }
    BSONObj record;
    try {
        record = fromjson(line);
    } catch (const DBException&) {
        // Not a guest log record, so the caller logs the line as raw guest output.
        return false;
    }

    // Only an exact integral id and the exact expected attribute set are accepted.
    const BSONElement idElem = record["id"];
    if (idElem.type() != BSONType::numberInt && idElem.type() != BSONType::numberLong) {
        return false;
    }
    const BSONElement attrElem = record["attr"];
    if (attrElem.type() != BSONType::object || attrElem.Obj().nFields() != 1) {
        return false;
    }
    const BSONObj attr = attrElem.Obj();

    switch (idElem.numberLong()) {
        case kPrintLogId: {
            const BSONElement jsPrint = attr["jsPrint"];
            if (jsPrint.type() != BSONType::string) {
                return false;
            }
            logv2::DynamicAttributes attrs;
            attrs.add("jsPrint", jsPrint.valueStringData());
            if (const BSONElement truncated = record["truncated"]; !truncated.eoo()) {
                const auto originalSize =
                    guestPrintOriginalSize(truncated, jsPrint.valueStringData().size());
                if (!originalSize) {
                    return false;
                }
                attrs.add("jsPrintOriginalSize", *originalSize);
            }
            logGuestRecord(kPrintLogId,
                           logv2::LogSeverity::Info(),
                           logv2::LogTag::kPlainShell,
                           "{jsPrint}",
                           attrs);
            return true;
        }
        case kPrintSuppressedLogId: {
            const BSONElement limitBytes = attr["limitBytes"];
            if (!limitBytes.isNumber()) {
                return false;
            }
            logv2::DynamicAttributes attrs;
            attrs.add("limitBytes", limitBytes.safeNumberLong());
            logGuestRecord(kPrintSuppressedLogId,
                           logv2::LogSeverity::Warning(),
                           logv2::LogTag::kNone,
                           "Suppressing further JavaScript print() output for this scope",
                           attrs);
            return true;
        }
        default:
            return false;
    }
}

}  // namespace mongo::mozjs::wasm
