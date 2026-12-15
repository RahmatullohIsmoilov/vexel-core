// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 The VexelUI Authors
//
// Private to vexel-window (Linux). A small D-Bus client: the wire protocol
// (marshalling, messages, SASL EXTERNAL authentication) and one connection
// to the session bus served by its own thread.
//
// Why not libdbus or sd-bus: the binary-size budget, no hard dependency on
// either library being installed, and one event loop that can sleep in
// poll() with no timers (0 wakeups when idle). The protocol subset is the
// one the desktop services need: method calls, replies, errors, signals,
// match rules and exported objects; no unix fd passing.
//
// Threading: everything on a Bus runs on its thread. Other threads hand
// work to it with Bus::run(); results go back to the UI thread with
// post_ui().

#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace vexel::window::dbus {

// ---- values ------------------------------------------------------------------

// A decoded D-Bus value. `type` is its signature code: y b n q i u x t d h
// s o g, 'a' (items = elements), '(' (items = fields), '{' (items = key,
// value) or 'v' (s = the contained signature, items[0] = the value).
struct Value {
    char type = 0;
    uint64_t u = 0;  // unsigned integers, booleans, bytes, fd indexes
    int64_t i = 0;   // signed integers
    double d = 0.0;  // doubles
    std::string s;   // strings, object paths, signatures; variant signature
    std::string elem_sig; // arrays: the element signature
    std::vector<Value> items;

    // Unwraps variants.
    const Value &plain() const;
    uint32_t as_u32() const;
    int32_t as_i32() const;
    bool as_bool() const;
    const std::string &as_str() const;
    // a{sv} / a{s?}: the value for `key` (variants unwrapped), or nullptr.
    const Value *find(std::string_view key) const;
};

// Index just past the complete type that starts at `sig[i]`, or npos.
size_t complete_type_end(std::string_view sig, size_t i);
bool valid_signature(std::string_view sig);
size_t alignment_of(char type);

// ---- marshalling -----------------------------------------------------------

class Writer {
  public:
    explicit Writer(size_t base = 0) : base_(base) {}
    std::string &bytes() { return buf_; }
    const std::string &bytes() const { return buf_; }

    void align(size_t n);
    void u8(uint8_t v);
    void boolean(bool v) { u32(v ? 1U : 0U); }
    void i16(int16_t v);
    void u16(uint16_t v);
    void i32(int32_t v);
    void u32(uint32_t v);
    void i64(int64_t v);
    void u64(uint64_t v);
    void f64(double v);
    void str(std::string_view v);
    void path(std::string_view v) { str(v); }
    void sig(std::string_view v);
    // Arrays: begin returns a marker for end. `elem_align` is the element
    // type's alignment (8 for structs and dict entries).
    struct ArrayMark {
        size_t length_at = 0;
        size_t start = 0;
    };
    ArrayMark begin_array(size_t elem_align);
    void end_array(const ArrayMark &m);
    void begin_struct() { align(8); }
    // A variant: the contained signature; the caller then writes the value.
    void variant(std::string_view contained_sig) { sig(contained_sig); }
    // Convenience: a{sv} entries.
    void dict_entry_begin() { align(8); }

    // Common variants.
    void variant_str(std::string_view v) {
        variant("s");
        str(v);
    }
    void variant_u32(uint32_t v) {
        variant("u");
        u32(v);
    }
    void variant_i32(int32_t v) {
        variant("i");
        i32(v);
    }
    void variant_bool(bool v) {
        variant("b");
        boolean(v);
    }
    void variant_path(std::string_view v) {
        variant("o");
        path(v);
    }

  private:
    void raw(const void *p, size_t n);
    void patch_u32(size_t at, uint32_t v);
    std::string buf_;
    size_t base_ = 0;
};

class Reader {
  public:
    Reader(const uint8_t *data, size_t size, bool big_endian, size_t base = 0)
        : data_(data), size_(size), big_(big_endian), base_(base) {}
    // Parse a sequence of complete types. False on malformed data.
    bool read(std::string_view signature, std::vector<Value> &out);
    size_t position() const { return pos_; }

  private:
    bool value(std::string_view sig, size_t &i, Value &out, int depth);
    bool align(size_t n);
    bool take(void *out, size_t n);
    template <typename T> bool num(T &out);
    const uint8_t *data_;
    size_t size_;
    bool big_;
    size_t base_;
    size_t pos_ = 0;
};

// ---- messages --------------------------------------------------------------

enum MessageType : uint8_t {
    kMethodCall = 1,
    kMethodReturn = 2,
    kError = 3,
    kSignal = 4
};

enum MessageFlags : uint8_t {
    kNoReplyExpected = 0x1,
    kNoAutoStart = 0x2
};

struct Message {
    uint8_t type = kMethodCall;
    uint8_t flags = 0;
    uint32_t serial = 0;
    uint32_t reply_serial = 0;
    std::string path;
    std::string interface;
    std::string member;
    std::string error_name;
    std::string destination;
    std::string sender;
    std::string signature;
    std::string body; // marshalled from offset 0 (8-aligned in the message)
    bool big_endian = false;

    static Message call(std::string_view destination, std::string_view path, std::string_view interface,
                        std::string_view member);
    static Message signal(std::string_view path, std::string_view interface, std::string_view member);
    // Decoded body. False on malformed data.
    bool args(std::vector<Value> &out) const;
    bool is_error() const { return type == kError; }
    // First string argument of an error (its message), for logs.
    std::string error_text() const;
};

// Serialize (serial must be set). Empty on invalid content.
std::string encode(const Message &m);
// Parse one message from the front of `data`. Returns the bytes consumed,
// 0 when more data is needed, and sets `bad` on garbage.
size_t decode(const uint8_t *data, size_t size, Message &out, bool &bad);

// ---- the session bus ---------------------------------------------------------

using ReplyFn = std::function<void(const Message &reply)>;
using SignalFn = std::function<void(const Message &signal)>;
// Handles a method call to an exported object. Return false to let the
// bus answer UnknownMethod.
using ObjectFn = std::function<bool(const Message &call)>;

class Bus {
  public:
    // The session bus, connected on first use (nullptr when there is none:
    // no DBUS_SESSION_BUS_ADDRESS or $XDG_RUNTIME_DIR/bus, or it refused).
    // Thread-safe.
    static Bus *session();
    // Test hook: drop the connection (and the thread) so the next
    // session() connects again, e.g. to a new bus address.
    static void reset_session();

    ~Bus();
    Bus(const Bus &) = delete;
    Bus &operator=(const Bus &) = delete;

    // Run `fn` on the bus thread. Thread-safe.
    void run(std::function<void()> fn);
    bool on_bus_thread() const;

    // ---- bus thread only -------------------------------------------------
    const std::string &unique_name() const { return unique_name_; }
    bool connected() const { return fd_ >= 0; }
    // Send a call; `on_reply` gets the reply or an error (also a
    // synthesized org.freedesktop.DBus.Error.NoReply after `timeout_ms`, or
    // ...Disconnected). Returns the serial (0 on failure, then on_reply has
    // been called with an error already).
    uint32_t call(Message m, ReplyFn on_reply, uint32_t timeout_ms = 25000);
    // Send without waiting for anything (signals, calls with no reply).
    bool send(Message m);
    void reply(const Message &to, const std::string &signature, std::string body);
    void reply_error(const Message &to, std::string_view name, std::string_view text);
    // Match a signal: the rule goes to the bus (AddMatch) and `fn` sees
    // signals that satisfy the given fields (empty = any). Returns an id.
    uint32_t add_match(std::string_view sender, std::string_view path, std::string_view interface,
                       std::string_view member, std::string_view arg0, SignalFn fn);
    void remove_match(uint32_t id);
    void export_object(const std::string &path, ObjectFn fn);
    void unexport_object(const std::string &path);
    // Ask for a well-known name (no queueing); `done(true)` when owned.
    void request_name(const std::string &name, std::function<void(bool)> done);
    void release_name(const std::string &name);

  private:
    Bus() = default;
    bool connect(const std::string &address);
    bool connect_socket(const std::string &address);
    bool authenticate();
    bool hello();
    void start_thread();
    void loop();
    void handle(Message &m);
    void handle_call(const Message &m);
    void fail_all(const char *why);
    bool write_all(const std::string &bytes);
    bool read_some();
    int next_timeout_ms() const;
    void expire_calls();

    struct Pending {
        ReplyFn fn;
        uint64_t deadline_ms = 0;
    };
    struct Match {
        uint32_t id = 0;
        std::string rule;
        std::string sender, path, interface, member, arg0;
        SignalFn fn;
    };

    int fd_ = -1;
    int wake_fd_ = -1;
    std::thread thread_;
    std::thread::id thread_id_;
    bool stop_ = false; // guarded by mutex_
    std::mutex mutex_;
    std::vector<std::function<void()>> jobs_; // guarded by mutex_
    std::string unique_name_;
    uint32_t next_serial_ = 1;
    std::string inbox_;
    std::map<uint32_t, Pending> pending_;
    std::vector<Match> matches_;
    uint32_t next_match_ = 1;
    std::map<std::string, ObjectFn> objects_;
};

// Milliseconds on the steady clock.
uint64_t now_ms();

} // namespace vexel::window::dbus
