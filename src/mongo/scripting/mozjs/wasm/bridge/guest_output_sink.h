// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace mongo::mozjs::wasm {

/**
 * Re-logs the WASM guest's stdout/stderr through the host log, so server-side JavaScript output
 * follows the server's log settings (--logpath, syslog, rotation) instead of bypassing them.
 *
 * Guest output is untrusted: only known records (server-side print() output and its suppression
 * notice) keep their legacy log id, and everything else is logged as raw guest output.
 *
 * Not thread-safe: wasmtime calls the callbacks on the thread running the guest, and a bridge runs
 * one guest call at a time.
 */
class GuestOutputSink {
public:
    enum class Stream { kStdout, kStderr };

    // Bytes one guest call may write; the first write that would exceed it, and everything after,
    // is dropped. Also bounds the buffered line. Well above the guest's own 64 KiB print() budget
    // plus JSON overhead.
    static constexpr uint64_t kCallByteBudget = 256 * 1024;

    // Scopes one guest call: one host-to-guest function call, e.g. a $where predicate on one
    // document. Resets the byte budget on entry and flushes the trailing partial line on exit.
    class CallScope {
    public:
        explicit CallScope(GuestOutputSink& sink) : _sink(sink) {
            _sink.beginCall();
        }
        ~CallScope() {
            _sink.flush();
        }
        CallScope(const CallScope&) = delete;
        CallScope& operator=(const CallScope&) = delete;

    private:
        GuestOutputSink& _sink;
    };

    GuestOutputSink() = default;
    GuestOutputSink(const GuestOutputSink&) = delete;
    GuestOutputSink& operator=(const GuestOutputSink&) = delete;

    // Callbacks for wasi_config_set_{stdout,stderr}_custom(); 'data' is the sink. They report the
    // full length even on error (wasmtime turns a short write into a guest I/O error) and catch
    // every exception, because wasmtime's Rust frames call them.
    static ptrdiff_t stdoutCallback(void* data, const unsigned char* bytes, size_t len) noexcept;
    static ptrdiff_t stderrCallback(void* data, const unsigned char* bytes, size_t len) noexcept;

    void write(Stream stream, std::string_view bytes);

    // Resets the per-call byte budget.
    void beginCall();

    // Logs any buffered partial line. Never throws: an error drops the call's output instead, so
    // it is safe to call from destructors.
    void flush();

private:
    ptrdiff_t _writeFromGuest(Stream stream, const unsigned char* bytes, size_t len);
    void _flushLine();
    // Logs the caught exception and drops the rest of the call's output, buffer included. Never
    // throws, since its callers (the WASI callbacks and flush()) must not.
    void _dropCallOutputOnException();
    void _emitLine(Stream stream, std::string_view line);
    bool _tryEmitKnownRecord(std::string_view line);

    // The partial line from '_bufStream' after its last newline; logged once complete or flushed.
    std::string _buf;
    Stream _bufStream{Stream::kStdout};

    uint64_t _callBytes{0};
    // Set once the call exceeds kCallByteBudget or fails to log; its remaining output is discarded.
    bool _suppressed{false};
};

}  // namespace mongo::mozjs::wasm
