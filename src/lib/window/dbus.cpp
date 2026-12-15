// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 The VexelUI Authors
//
// vexel-window D-Bus client (Linux). See dbus.hpp.
//
// Specification: https://dbus.freedesktop.org/doc/dbus-specification.html
// (marshalling, message format, SASL EXTERNAL, match rules). Messages are
// written little-endian; both byte orders are read.

#include "dbus.hpp"

#if defined(__linux__)

#include "window_impl.hpp"

#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <new>

namespace vexel::window::dbus {

uint64_t now_ms() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count());
}

// ---- values ------------------------------------------------------------------

const Value &Value::plain() const {
    const Value *v = this;
    while (v->type == 'v' && !v->items.empty()) {
        v = &v->items[0];
    }
    return *v;
}

uint32_t Value::as_u32() const {
    const Value &v = plain();
    switch (v.type) {
    case 'n':
    case 'i':
    case 'x':
        return static_cast<uint32_t>(v.i);
    default:
        return static_cast<uint32_t>(v.u);
    }
}

int32_t Value::as_i32() const {
    const Value &v = plain();
    switch (v.type) {
    case 'n':
    case 'i':
    case 'x':
        return static_cast<int32_t>(v.i);
    default:
        return static_cast<int32_t>(v.u);
    }
}

bool Value::as_bool() const { return plain().u != 0; }

const std::string &Value::as_str() const { return plain().s; }

const Value *Value::find(std::string_view key) const {
    const Value &v = plain();
    if (v.type != 'a') {
        return nullptr;
    }
    for (const Value &e : v.items) {
        if (e.type == '{' && e.items.size() == 2 && e.items[0].s == key) {
            return &e.items[1].plain();
        }
    }
    return nullptr;
}

size_t alignment_of(char type) {
    switch (type) {
    case 'y':
    case 'g':
    case 'v':
        return 1;
    case 'n':
    case 'q':
        return 2;
    case 'b':
    case 'i':
    case 'u':
    case 'h':
    case 's':
    case 'o':
    case 'a':
        return 4;
    case 'x':
    case 't':
    case 'd':
    case '(':
    case '{':
        return 8;
    default:
        return 1;
    }
}

size_t complete_type_end(std::string_view sig, size_t i) {
    if (i >= sig.size()) {
        return std::string_view::npos;
    }
    switch (sig[i]) {
    case 'y':
    case 'b':
    case 'n':
    case 'q':
    case 'i':
    case 'u':
    case 'x':
    case 't':
    case 'd':
    case 'h':
    case 's':
    case 'o':
    case 'g':
    case 'v':
        return i + 1;
    case 'a':
        return complete_type_end(sig, i + 1);
    case '(': {
        size_t j = i + 1;
        if (j < sig.size() && sig[j] == ')') {
            return std::string_view::npos; // empty struct
        }
        while (j < sig.size() && sig[j] != ')') {
            j = complete_type_end(sig, j);
            if (j == std::string_view::npos) {
                return j;
            }
        }
        return j < sig.size() ? j + 1 : std::string_view::npos;
    }
    case '{': {
        // Key: a basic type; then one complete type; then '}'.
        size_t j = i + 1;
        if (j >= sig.size() || std::strchr("ybnqiuxtdhsog", sig[j]) == nullptr) {
            return std::string_view::npos;
        }
        j = complete_type_end(sig, j + 1);
        if (j == std::string_view::npos || j >= sig.size() || sig[j] != '}') {
            return std::string_view::npos;
        }
        return j + 1;
    }
    default:
        return std::string_view::npos;
    }
}

bool valid_signature(std::string_view sig) {
    if (sig.size() > 255) {
        return false;
    }
    size_t i = 0;
    while (i < sig.size()) {
        if (sig[i] == '{') {
            return false; // dict entries only inside arrays
        }
        i = complete_type_end(sig, i);
        if (i == std::string_view::npos) {
            return false;
        }
    }
    return true;
}

// ---- Writer ----------------------------------------------------------------

void Writer::raw(const void *p, size_t n) { buf_.append(static_cast<const char *>(p), n); }

void Writer::align(size_t n) {
    while ((base_ + buf_.size()) % n != 0) {
        buf_.push_back('\0');
    }
}

void Writer::patch_u32(size_t at, uint32_t v) { std::memcpy(&buf_[at], &v, 4); }

void Writer::u8(uint8_t v) { raw(&v, 1); }
void Writer::i16(int16_t v) {
    align(2);
    raw(&v, 2);
}
void Writer::u16(uint16_t v) {
    align(2);
    raw(&v, 2);
}
void Writer::i32(int32_t v) {
    align(4);
    raw(&v, 4);
}
void Writer::u32(uint32_t v) {
    align(4);
    raw(&v, 4);
}
void Writer::i64(int64_t v) {
    align(8);
    raw(&v, 8);
}
void Writer::u64(uint64_t v) {
    align(8);
    raw(&v, 8);
}
void Writer::f64(double v) {
    align(8);
    raw(&v, 8);
}

void Writer::str(std::string_view v) {
    u32(static_cast<uint32_t>(v.size()));
    raw(v.data(), v.size());
    buf_.push_back('\0');
}

void Writer::sig(std::string_view v) {
    u8(static_cast<uint8_t>(v.size()));
    raw(v.data(), v.size());
    buf_.push_back('\0');
}

Writer::ArrayMark Writer::begin_array(size_t elem_align) {
    ArrayMark m;
    align(4);
    m.length_at = buf_.size();
    u32(0);
    align(elem_align); // padding before the first element is not counted
    m.start = buf_.size();
    return m;
}

void Writer::end_array(const ArrayMark &m) {
    patch_u32(m.length_at, static_cast<uint32_t>(buf_.size() - m.start));
}

// ---- Reader ----------------------------------------------------------------

bool Reader::align(size_t n) {
    while ((base_ + pos_) % n != 0) {
        if (pos_ >= size_) {
            return false;
        }
        ++pos_;
    }
    return true;
}

bool Reader::take(void *out, size_t n) {
    if (pos_ + n > size_) {
        return false;
    }
    std::memcpy(out, data_ + pos_, n);
    pos_ += n;
    return true;
}

template <typename T> bool Reader::num(T &out) {
    if (!align(sizeof(T)) || !take(&out, sizeof(T))) {
        return false;
    }
    if (big_ && sizeof(T) > 1) {
        auto *b = reinterpret_cast<unsigned char *>(&out);
        std::reverse(b, b + sizeof(T));
    }
    return true;
}

bool Reader::value(std::string_view sig, size_t &i, Value &out, int depth) {
    if (depth > 64 || i >= sig.size()) {
        return false;
    }
    const char t = sig[i];
    out.type = t;
    switch (t) {
    case 'y': {
        uint8_t v = 0;
        if (!take(&v, 1)) {
            return false;
        }
        out.u = v;
        ++i;
        return true;
    }
    case 'b':
    case 'u':
    case 'h': {
        uint32_t v = 0;
        if (!num(v)) {
            return false;
        }
        out.u = v;
        ++i;
        return true;
    }
    case 'q': {
        uint16_t v = 0;
        if (!num(v)) {
            return false;
        }
        out.u = v;
        ++i;
        return true;
    }
    case 'n': {
        int16_t v = 0;
        if (!num(v)) {
            return false;
        }
        out.i = v;
        ++i;
        return true;
    }
    case 'i': {
        int32_t v = 0;
        if (!num(v)) {
            return false;
        }
        out.i = v;
        ++i;
        return true;
    }
    case 'x': {
        int64_t v = 0;
        if (!num(v)) {
            return false;
        }
        out.i = v;
        ++i;
        return true;
    }
    case 't': {
        uint64_t v = 0;
        if (!num(v)) {
            return false;
        }
        out.u = v;
        ++i;
        return true;
    }
    case 'd': {
        double v = 0.0;
        if (!num(v)) {
            return false;
        }
        out.d = v;
        ++i;
        return true;
    }
    case 's':
    case 'o': {
        uint32_t n = 0;
        if (!num(n) || pos_ + n + 1 > size_ || data_[pos_ + n] != 0) {
            return false;
        }
        out.s.assign(reinterpret_cast<const char *>(data_ + pos_), n);
        pos_ += n + 1;
        ++i;
        return true;
    }
    case 'g': {
        uint8_t n = 0;
        if (!take(&n, 1) || pos_ + n + 1U > size_ || data_[pos_ + n] != 0) {
            return false;
        }
        out.s.assign(reinterpret_cast<const char *>(data_ + pos_), n);
        pos_ += n + 1U;
        ++i;
        return true;
    }
    case 'v': {
        Value sigv;
        size_t si = 0;
        if (!value("g", si, sigv, depth + 1)) {
            return false;
        }
        out.s = sigv.s;
        if (complete_type_end(out.s, 0) != out.s.size()) {
            return false; // a variant holds exactly one complete type
        }
        out.items.emplace_back();
        size_t vi = 0;
        if (!value(out.s, vi, out.items.back(), depth + 1)) {
            return false;
        }
        ++i;
        return true;
    }
    case 'a': {
        const size_t elem_end = complete_type_end(sig, i + 1);
        if (elem_end == std::string_view::npos) {
            return false;
        }
        out.elem_sig = std::string(sig.substr(i + 1, elem_end - i - 1));
        uint32_t n = 0;
        if (!num(n) || n > 64U * 1024U * 1024U || !align(alignment_of(sig[i + 1]))) {
            return false;
        }
        const size_t end = pos_ + n;
        if (end > size_) {
            return false;
        }
        while (pos_ < end) {
            out.items.emplace_back();
            size_t ei = i + 1;
            if (!value(sig, ei, out.items.back(), depth + 1)) {
                return false;
            }
        }
        if (pos_ != end) {
            return false;
        }
        i = elem_end;
        return true;
    }
    case '(':
    case '{': {
        if (!align(8)) {
            return false;
        }
        const char close = t == '(' ? ')' : '}';
        size_t j = i + 1;
        while (j < sig.size() && sig[j] != close) {
            out.items.emplace_back();
            if (!value(sig, j, out.items.back(), depth + 1)) {
                return false;
            }
        }
        if (j >= sig.size()) {
            return false;
        }
        i = j + 1;
        return true;
    }
    default:
        return false;
    }
}

bool Reader::read(std::string_view signature, std::vector<Value> &out) {
    size_t i = 0;
    while (i < signature.size()) {
        out.emplace_back();
        if (!value(signature, i, out.back(), 0)) {
            return false;
        }
    }
    return true;
}

// ---- messages --------------------------------------------------------------

Message Message::call(std::string_view destination, std::string_view path, std::string_view interface,
                      std::string_view member) {
    Message m;
    m.type = kMethodCall;
    m.destination = std::string(destination);
    m.path = std::string(path);
    m.interface = std::string(interface);
    m.member = std::string(member);
    return m;
}

Message Message::signal(std::string_view path, std::string_view interface, std::string_view member) {
    Message m;
    m.type = kSignal;
    m.flags = kNoReplyExpected;
    m.path = std::string(path);
    m.interface = std::string(interface);
    m.member = std::string(member);
    return m;
}

bool Message::args(std::vector<Value> &out) const {
    out.clear();
    Reader r(reinterpret_cast<const uint8_t *>(body.data()), body.size(), big_endian);
    return r.read(signature, out);
}

std::string Message::error_text() const {
    std::vector<Value> a;
    if (args(a) && !a.empty() && a[0].type == 's') {
        return error_name + ": " + a[0].s;
    }
    return error_name;
}

namespace {

void field_str(Writer &w, uint8_t code, const char *sig, const std::string &v) {
    if (v.empty()) {
        return;
    }
    w.begin_struct();
    w.u8(code);
    w.variant(sig);
    if (sig[0] == 'g') {
        w.sig(v);
    } else {
        w.str(v);
    }
}

} // namespace

std::string encode(const Message &m) {
    if (!valid_signature(m.signature) || m.body.size() > 128U * 1024U * 1024U) {
        return std::string();
    }
    Writer w;
    w.u8('l');
    w.u8(m.type);
    w.u8(m.flags);
    w.u8(1); // protocol version
    w.u32(static_cast<uint32_t>(m.body.size()));
    w.u32(m.serial);
    const Writer::ArrayMark fields = w.begin_array(8);
    field_str(w, 1, "o", m.path);
    field_str(w, 2, "s", m.interface);
    field_str(w, 3, "s", m.member);
    field_str(w, 4, "s", m.error_name);
    if (m.reply_serial != 0) {
        w.begin_struct();
        w.u8(5);
        w.variant_u32(m.reply_serial);
    }
    field_str(w, 6, "s", m.destination);
    field_str(w, 8, "g", m.signature);
    w.end_array(fields);
    w.align(8);
    std::string out = std::move(w.bytes());
    out += m.body;
    return out;
}

size_t decode(const uint8_t *data, size_t size, Message &out, bool &bad) {
    bad = false;
    if (size < 16) {
        return 0;
    }
    const bool big = data[0] == 'B';
    if (!big && data[0] != 'l') {
        bad = true;
        return 0;
    }
    auto u32_at = [&](size_t at) {
        uint32_t v = 0;
        std::memcpy(&v, data + at, 4);
        if (big) {
            v = ((v & 0xFFU) << 24U) | ((v & 0xFF00U) << 8U) | ((v >> 8U) & 0xFF00U) | (v >> 24U);
        }
        return v;
    };
    const uint32_t body_len = u32_at(4);
    const uint32_t fields_len = u32_at(12);
    if (body_len > 128U * 1024U * 1024U || fields_len > 64U * 1024U * 1024U) {
        bad = true;
        return 0;
    }
    const size_t header_end = (16U + fields_len + 7U) & ~static_cast<size_t>(7U);
    const size_t total = header_end + body_len;
    if (size < total) {
        return 0;
    }
    Reader r(data, header_end, big);
    std::vector<Value> header;
    if (!r.read("yyyyuua(yv)", header) || header.size() != 7) {
        bad = true;
        return 0;
    }
    out = Message{};
    out.big_endian = big;
    out.type = static_cast<uint8_t>(header[1].u);
    out.flags = static_cast<uint8_t>(header[2].u);
    out.serial = static_cast<uint32_t>(header[5].u);
    for (const Value &f : header[6].items) {
        if (f.items.size() != 2) {
            continue;
        }
        const Value &v = f.items[1].plain();
        switch (f.items[0].u) {
        case 1: out.path = v.s; break;
        case 2: out.interface = v.s; break;
        case 3: out.member = v.s; break;
        case 4: out.error_name = v.s; break;
        case 5: out.reply_serial = static_cast<uint32_t>(v.u); break;
        case 6: out.destination = v.s; break;
        case 7: out.sender = v.s; break;
        case 8: out.signature = v.s; break;
        default: break;
        }
    }
    out.body.assign(reinterpret_cast<const char *>(data + header_end), body_len);
    return total;
}

// ---- Bus ---------------------------------------------------------------------

namespace {

std::mutex &session_mutex() {
    static std::mutex m;
    return m;
}

std::unique_ptr<Bus> &session_slot() {
    static std::unique_ptr<Bus> bus;
    return bus;
}

bool &session_failed() {
    static bool failed = false;
    return failed;
}

std::string unescape_address(std::string_view v) {
    std::string out;
    for (size_t i = 0; i < v.size(); ++i) {
        if (v[i] == '%' && i + 2 < v.size()) {
            auto hex = [](char c) {
                return c >= '0' && c <= '9'   ? c - '0'
                       : c >= 'a' && c <= 'f' ? c - 'a' + 10
                       : c >= 'A' && c <= 'F' ? c - 'A' + 10
                                              : -1;
            };
            const int hi = hex(v[i + 1]);
            const int lo = hex(v[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>(hi * 16 + lo));
                i += 2;
                continue;
            }
        }
        out.push_back(v[i]);
    }
    return out;
}

Message error_message(uint32_t reply_serial, const char *name, const char *text) {
    Message m;
    m.type = kError;
    m.reply_serial = reply_serial;
    m.error_name = name;
    Writer w;
    w.str(text);
    m.signature = "s";
    m.body = std::move(w.bytes());
    return m;
}

} // namespace

Bus *Bus::session() {
    std::lock_guard<std::mutex> lock(session_mutex());
    std::unique_ptr<Bus> &slot = session_slot();
    if (slot) {
        return slot.get();
    }
    if (session_failed()) {
        return nullptr;
    }
    EventLoop::instance(); // constructed first, so destroyed after the bus
    std::string address = get_env("DBUS_SESSION_BUS_ADDRESS");
    if (address.empty()) {
        const std::string runtime = get_env("XDG_RUNTIME_DIR");
        if (!runtime.empty()) {
            address = "unix:path=" + runtime + "/bus";
        }
    }
    std::unique_ptr<Bus> bus(new (std::nothrow) Bus());
    if (!bus || address.empty() || !bus->connect(address)) {
        session_failed() = true;
        return nullptr;
    }
    bus->start_thread();
    slot = std::move(bus);
    return slot.get();
}

void Bus::reset_session() {
    std::unique_ptr<Bus> old;
    {
        std::lock_guard<std::mutex> lock(session_mutex());
        old = std::move(session_slot());
        session_failed() = false;
    }
    old.reset(); // joins its thread outside the lock
}

Bus::~Bus() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stop_ = true;
    }
    if (wake_fd_ >= 0) {
        const uint64_t one = 1;
        ssize_t n = write(wake_fd_, &one, sizeof(one));
        (void)n;
    }
    if (thread_.joinable()) {
        thread_.join();
    }
    if (fd_ >= 0) {
        close(fd_);
    }
    if (wake_fd_ >= 0) {
        close(wake_fd_);
    }
}

bool Bus::connect(const std::string &address) {
    // Several addresses may be listed (';'); use the first that connects.
    size_t start = 0;
    while (start <= address.size()) {
        size_t end = address.find(';', start);
        if (end == std::string::npos) {
            end = address.size();
        }
        const std::string one = address.substr(start, end - start);
        start = end + 1;
        if (one.empty()) {
            continue;
        }
        if (connect_socket(one) && authenticate() && hello()) {
            wake_fd_ = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
            if (wake_fd_ < 0) {
                close(fd_);
                fd_ = -1;
                return false;
            }
            return true;
        }
        if (fd_ >= 0) {
            close(fd_);
            fd_ = -1;
        }
    }
    return false;
}

bool Bus::connect_socket(const std::string &address) {
    if (address.compare(0, 5, "unix:") != 0) {
        return false; // tcp: and others are not used for session buses
    }
    std::string path;
    bool abstract = false;
    size_t pos = 5;
    while (pos < address.size()) {
        size_t end = address.find(',', pos);
        if (end == std::string::npos) {
            end = address.size();
        }
        const std::string kv = address.substr(pos, end - pos);
        pos = end + 1;
        const size_t eq = kv.find('=');
        if (eq == std::string::npos) {
            continue;
        }
        const std::string key = kv.substr(0, eq);
        const std::string value = unescape_address(std::string_view(kv).substr(eq + 1));
        if (key == "path") {
            path = value;
        } else if (key == "abstract") {
            path = value;
            abstract = true;
        }
    }
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    const size_t room = sizeof(addr.sun_path) - (abstract ? 1U : 0U);
    if (path.empty() || path.size() >= room) {
        return false;
    }
    std::memcpy(addr.sun_path + (abstract ? 1 : 0), path.data(), path.size());
    const auto len = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + path.size() + (abstract ? 1U : 1U));
    fd_ = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd_ < 0) {
        return false;
    }
    int r = 0;
    do {
        r = ::connect(fd_, reinterpret_cast<const sockaddr *>(&addr),
                      abstract ? static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + 1U + path.size()) : len);
    } while (r < 0 && errno == EINTR);
    return r == 0;
}

bool Bus::write_all(const std::string &bytes) {
    size_t done = 0;
    while (done < bytes.size()) {
        const ssize_t n = ::send(fd_, bytes.data() + done, bytes.size() - done, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                pollfd p{fd_, POLLOUT, 0};
                poll(&p, 1, 1000);
                continue;
            }
            return false;
        }
        done += static_cast<size_t>(n);
    }
    return true;
}

bool Bus::authenticate() {
    // SASL: a NUL byte, then EXTERNAL with our uid in hex.
    char uid[32];
    std::snprintf(uid, sizeof(uid), "%u", static_cast<unsigned>(getuid()));
    std::string hex;
    static const char *digits = "0123456789abcdef";
    for (const char *c = uid; *c != '\0'; ++c) {
        hex.push_back(digits[(static_cast<unsigned char>(*c) >> 4U) & 0xFU]);
        hex.push_back(digits[static_cast<unsigned char>(*c) & 0xFU]);
    }
    std::string first("\0AUTH EXTERNAL ", 15);
    first += hex + "\r\n";
    if (!write_all(first)) {
        return false;
    }
    // Read lines with a deadline (the daemon answers at once).
    auto read_line = [this](std::string &line) {
        line.clear();
        const uint64_t deadline = now_ms() + 3000;
        while (line.size() < 2 || line.compare(line.size() - 2, 2, "\r\n") != 0) {
            const uint64_t now = now_ms();
            if (now >= deadline || line.size() > 4096) {
                return false;
            }
            pollfd p{fd_, POLLIN, 0};
            if (poll(&p, 1, static_cast<int>(deadline - now)) <= 0) {
                return false;
            }
            char c = 0;
            const ssize_t n = ::recv(fd_, &c, 1, 0);
            if (n <= 0) {
                return false;
            }
            line.push_back(c);
        }
        return true;
    };
    std::string line;
    if (!read_line(line)) {
        return false;
    }
    if (line.compare(0, 4, "DATA") == 0) {
        if (!write_all("DATA\r\n") || !read_line(line)) {
            return false;
        }
    }
    if (line.compare(0, 2, "OK") != 0) {
        return false;
    }
    return write_all("BEGIN\r\n");
}

bool Bus::hello() {
    Message m = Message::call("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "Hello");
    m.serial = next_serial_++;
    if (!write_all(encode(m))) {
        return false;
    }
    const uint64_t deadline = now_ms() + 3000;
    for (;;) {
        bool bad = false;
        Message reply;
        const size_t used = decode(reinterpret_cast<const uint8_t *>(inbox_.data()), inbox_.size(), reply, bad);
        if (bad) {
            return false;
        }
        if (used > 0) {
            inbox_.erase(0, used);
            if (reply.reply_serial == m.serial) {
                std::vector<Value> a;
                if (reply.type != kMethodReturn || !reply.args(a) || a.empty()) {
                    return false;
                }
                unique_name_ = a[0].s;
                return !unique_name_.empty();
            }
            continue; // NameAcquired and friends
        }
        const uint64_t now = now_ms();
        if (now >= deadline) {
            return false;
        }
        pollfd p{fd_, POLLIN, 0};
        if (poll(&p, 1, static_cast<int>(deadline - now)) <= 0 || !read_some()) {
            return false;
        }
    }
}

bool Bus::read_some() {
    char buf[16384];
    for (;;) {
        const ssize_t n = ::recv(fd_, buf, sizeof(buf), MSG_DONTWAIT);
        if (n > 0) {
            inbox_.append(buf, static_cast<size_t>(n));
            if (static_cast<size_t>(n) < sizeof(buf)) {
                return true;
            }
            continue;
        }
        if (n == 0) {
            return false; // the bus went away
        }
        if (errno == EINTR) {
            continue;
        }
        return errno == EAGAIN || errno == EWOULDBLOCK;
    }
}

void Bus::start_thread() {
    thread_ = std::thread([this] { loop(); });
    thread_id_ = thread_.get_id();
}

bool Bus::on_bus_thread() const { return std::this_thread::get_id() == thread_id_; }

void Bus::run(std::function<void()> fn) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        jobs_.push_back(std::move(fn));
    }
    const uint64_t one = 1;
    ssize_t n = write(wake_fd_, &one, sizeof(one));
    (void)n;
}

int Bus::next_timeout_ms() const {
    if (pending_.empty()) {
        return -1; // idle: sleep until the bus or a job wakes us
    }
    uint64_t next = UINT64_MAX;
    for (const auto &p : pending_) {
        next = std::min(next, p.second.deadline_ms);
    }
    const uint64_t now = now_ms();
    return next <= now ? 0 : static_cast<int>(std::min<uint64_t>(next - now, 0x7FFFFFFF));
}

void Bus::expire_calls() {
    const uint64_t now = now_ms();
    std::vector<std::pair<uint32_t, ReplyFn>> expired;
    for (auto it = pending_.begin(); it != pending_.end();) {
        if (it->second.deadline_ms <= now) {
            expired.emplace_back(it->first, std::move(it->second.fn));
            it = pending_.erase(it);
        } else {
            ++it;
        }
    }
    for (auto &e : expired) {
        e.second(error_message(e.first, "org.freedesktop.DBus.Error.NoReply", "timed out"));
    }
}

void Bus::fail_all(const char *why) {
    if (fd_ >= 0) {
        close(fd_);
        fd_ = -1;
    }
    auto pending = std::move(pending_);
    pending_.clear();
    for (auto &p : pending) {
        p.second.fn(error_message(p.first, "org.freedesktop.DBus.Error.Disconnected", why));
    }
}

void Bus::loop() {
    for (;;) {
        std::vector<std::function<void()>> jobs;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stop_) {
                return;
            }
            jobs.swap(jobs_);
        }
        for (auto &job : jobs) {
            job();
        }
        // Complete messages already read.
        while (fd_ >= 0) {
            bool bad = false;
            Message m;
            const size_t used = decode(reinterpret_cast<const uint8_t *>(inbox_.data()), inbox_.size(), m, bad);
            if (bad) {
                fail_all("malformed message from the bus");
                break;
            }
            if (used == 0) {
                break;
            }
            inbox_.erase(0, used);
            handle(m);
        }
        expire_calls();
        pollfd fds[2] = {{wake_fd_, POLLIN, 0}, {fd_, POLLIN, 0}};
        const nfds_t count = fd_ >= 0 ? 2 : 1;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stop_ || !jobs_.empty()) {
                continue;
            }
        }
        int r = 0;
        do {
            r = poll(fds, count, next_timeout_ms());
        } while (r < 0 && errno == EINTR);
        if ((fds[0].revents & POLLIN) != 0) {
            uint64_t value = 0;
            ssize_t n = read(wake_fd_, &value, sizeof(value));
            (void)n;
        }
        if (count == 2 && (fds[1].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
            if (!read_some()) {
                fail_all("the session bus closed the connection");
            }
        }
    }
}

bool Bus::send(Message m) {
    if (fd_ < 0) {
        return false;
    }
    m.serial = next_serial_++;
    if (next_serial_ == 0) {
        next_serial_ = 1;
    }
    const std::string bytes = encode(m);
    if (bytes.empty()) {
        return false;
    }
    if (!write_all(bytes)) {
        fail_all("write to the session bus failed");
        return false;
    }
    return true;
}

uint32_t Bus::call(Message m, ReplyFn on_reply, uint32_t timeout_ms) {
    if (fd_ < 0) {
        on_reply(error_message(0, "org.freedesktop.DBus.Error.Disconnected", "not connected"));
        return 0;
    }
    m.type = kMethodCall;
    m.flags &= static_cast<uint8_t>(~kNoReplyExpected);
    const uint32_t serial = next_serial_;
    pending_[serial] = Pending{std::move(on_reply), now_ms() + timeout_ms};
    if (!send(std::move(m))) {
        auto it = pending_.find(serial);
        if (it != pending_.end()) {
            ReplyFn fn = std::move(it->second.fn);
            pending_.erase(it);
            fn(error_message(serial, "org.freedesktop.DBus.Error.Failed", "could not send"));
        }
        return 0;
    }
    return serial;
}

void Bus::reply(const Message &to, const std::string &signature, std::string body) {
    if ((to.flags & kNoReplyExpected) != 0) {
        return;
    }
    Message m;
    m.type = kMethodReturn;
    m.flags = kNoReplyExpected;
    m.reply_serial = to.serial;
    m.destination = to.sender;
    m.signature = signature;
    m.body = std::move(body);
    send(std::move(m));
}

void Bus::reply_error(const Message &to, std::string_view name, std::string_view text) {
    if ((to.flags & kNoReplyExpected) != 0) {
        return;
    }
    Message m = error_message(to.serial, std::string(name).c_str(), std::string(text).c_str());
    m.flags = kNoReplyExpected;
    m.destination = to.sender;
    send(std::move(m));
}

uint32_t Bus::add_match(std::string_view sender, std::string_view path, std::string_view interface,
                        std::string_view member, std::string_view arg0, SignalFn fn) {
    Match match;
    match.id = next_match_++;
    match.sender = std::string(sender);
    match.path = std::string(path);
    match.interface = std::string(interface);
    match.member = std::string(member);
    match.arg0 = std::string(arg0);
    match.fn = std::move(fn);
    std::string rule = "type='signal'";
    auto add = [&rule](const char *key, const std::string &v) {
        if (!v.empty()) {
            rule += std::string(",") + key + "='" + v + "'";
        }
    };
    add("sender", match.sender);
    add("path", match.path);
    add("interface", match.interface);
    add("member", match.member);
    add("arg0", match.arg0);
    match.rule = rule;
    Message m = Message::call("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "AddMatch");
    Writer w;
    w.str(rule);
    m.signature = "s";
    m.body = std::move(w.bytes());
    call(std::move(m), [](const Message &) {});
    const uint32_t id = match.id;
    matches_.push_back(std::move(match));
    return id;
}

void Bus::remove_match(uint32_t id) {
    auto it = std::find_if(matches_.begin(), matches_.end(), [id](const Match &m) { return m.id == id; });
    if (it == matches_.end()) {
        return;
    }
    Message m =
        Message::call("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "RemoveMatch");
    Writer w;
    w.str(it->rule);
    m.signature = "s";
    m.body = std::move(w.bytes());
    matches_.erase(it);
    call(std::move(m), [](const Message &) {});
}

void Bus::export_object(const std::string &path, ObjectFn fn) { objects_[path] = std::move(fn); }

void Bus::unexport_object(const std::string &path) { objects_.erase(path); }

void Bus::request_name(const std::string &name, std::function<void(bool)> done) {
    Message m =
        Message::call("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "RequestName");
    Writer w;
    w.str(name);
    w.u32(0x4); // DBUS_NAME_FLAG_DO_NOT_QUEUE
    m.signature = "su";
    m.body = std::move(w.bytes());
    call(std::move(m), [done = std::move(done)](const Message &reply) {
        std::vector<Value> a;
        // 1 = primary owner, 4 = already owner.
        done(!reply.is_error() && reply.args(a) && !a.empty() && (a[0].u == 1 || a[0].u == 4));
    });
}

void Bus::release_name(const std::string &name) {
    Message m =
        Message::call("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "ReleaseName");
    Writer w;
    w.str(name);
    m.signature = "s";
    m.body = std::move(w.bytes());
    call(std::move(m), [](const Message &) {});
}

void Bus::handle(Message &m) {
    switch (m.type) {
    case kMethodReturn:
    case kError: {
        auto it = pending_.find(m.reply_serial);
        if (it != pending_.end()) {
            ReplyFn fn = std::move(it->second.fn);
            pending_.erase(it);
            fn(m);
        }
        break;
    }
    case kSignal: {
        // Copy the handlers first: one may add or remove matches.
        std::vector<SignalFn> fire;
        std::string arg0;
        bool arg0_read = false;
        for (const Match &match : matches_) {
            if ((!match.path.empty() && match.path != m.path) ||
                (!match.interface.empty() && match.interface != m.interface) ||
                (!match.member.empty() && match.member != m.member)) {
                continue;
            }
            // The sender of a well-known name is reported as its unique
            // name, so `sender` is only checked when it is a unique name.
            if (!match.sender.empty() && match.sender[0] == ':' && match.sender != m.sender) {
                continue;
            }
            if (!match.arg0.empty()) {
                if (!arg0_read) {
                    std::vector<Value> a;
                    if (m.args(a) && !a.empty() && (a[0].type == 's' || a[0].type == 'o')) {
                        arg0 = a[0].s;
                    }
                    arg0_read = true;
                }
                if (arg0 != match.arg0) {
                    continue;
                }
            }
            fire.push_back(match.fn);
        }
        for (const SignalFn &fn : fire) {
            fn(m);
        }
        break;
    }
    case kMethodCall:
        handle_call(m);
        break;
    default:
        break;
    }
}

void Bus::handle_call(const Message &m) {
    if (m.interface == "org.freedesktop.DBus.Peer") {
        if (m.member == "Ping") {
            reply(m, "", std::string());
        } else if (m.member == "GetMachineId") {
            Writer w;
            w.str("00000000000000000000000000000000");
            reply(m, "s", std::move(w.bytes()));
        } else {
            reply_error(m, "org.freedesktop.DBus.Error.UnknownMethod", "unknown method");
        }
        return;
    }
    auto it = objects_.find(m.path);
    if (it != objects_.end()) {
        ObjectFn fn = it->second; // a handler may unexport itself
        if (fn(m)) {
            return;
        }
        reply_error(m, "org.freedesktop.DBus.Error.UnknownMethod", "unknown method");
        return;
    }
    if (m.interface == "org.freedesktop.DBus.Introspectable" || m.interface.empty()) {
        // Unknown paths: list the exported children so tools can browse.
        std::string xml = "<!DOCTYPE node PUBLIC \"-//freedesktop//DTD D-BUS Object Introspection 1.0//EN\" "
                          "\"http://www.freedesktop.org/standards/dbus/1.0/introspect.dtd\">\n<node>";
        const std::string prefix = m.path == "/" ? "/" : m.path + "/";
        std::vector<std::string> children;
        for (const auto &o : objects_) {
            if (o.first.compare(0, prefix.size(), prefix) == 0) {
                std::string child = o.first.substr(prefix.size());
                child = child.substr(0, child.find('/'));
                if (std::find(children.begin(), children.end(), child) == children.end()) {
                    children.push_back(child);
                }
            }
        }
        for (const std::string &c : children) {
            xml += "<node name=\"" + c + "\"/>";
        }
        xml += "</node>\n";
        if (m.member == "Introspect") {
            Writer w;
            w.str(xml);
            reply(m, "s", std::move(w.bytes()));
            return;
        }
    }
    reply_error(m, "org.freedesktop.DBus.Error.UnknownObject", "no such object");
}

} // namespace vexel::window::dbus

#endif // __linux__
