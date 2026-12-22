// dbus_client.h - Minimal self-contained Linux D-Bus 1.0 wire-protocol client.
//
// Zero external shared-library dependencies (uses only POSIX AF_UNIX sockets
// and SCM_RIGHTS for Unix FD passing, required by BlueZ MediaTransport1.Acquire).
// Compiles cleanly as a no-op stub on non-Linux platforms (macOS/Windows host_sim).

#ifndef BT_SAMPLER_DBUS_CLIENT_H
#define BT_SAMPLER_DBUS_CLIENT_H

#include <chrono>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <string>
#include <vector>
#include <deque>
#include <functional>

#ifdef __linux__
#include <cerrno>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace bts {

// ---------------------------------------------------------------------------
// D-Bus wire constants
// ---------------------------------------------------------------------------
static constexpr uint8_t kDBusTypeMethodCall   = 1;
static constexpr uint8_t kDBusTypeMethodReturn = 2;
static constexpr uint8_t kDBusTypeError        = 3;
static constexpr uint8_t kDBusTypeSignal       = 4;

static constexpr uint8_t kDBusFieldPath        = 1;
static constexpr uint8_t kDBusFieldInterface   = 2;
static constexpr uint8_t kDBusFieldMember      = 3;
static constexpr uint8_t kDBusFieldErrorName   = 4;
static constexpr uint8_t kDBusFieldReplySerial = 5;
static constexpr uint8_t kDBusFieldDestination = 6;
static constexpr uint8_t kDBusFieldSender      = 7;
static constexpr uint8_t kDBusFieldSignature   = 8;
static constexpr uint8_t kDBusFieldUnixFds     = 9;

// ---------------------------------------------------------------------------
// Signature alignment & element-end helpers
// ---------------------------------------------------------------------------
inline size_t dbusTypeAlign(char c)
{
    switch (c)
    {
        case 'y': case 'g': case 'v': return 1;
        case 'n': case 'q': return 2;
        case 'b': case 'i': case 'u': case 'h': case 's': case 'o': case 'a': return 4;
        case 'x': case 't': case 'd': case '(': case '{': return 8;
        default: return 1;
    }
}

// Given a signature string and position `pos`, returns index just past one complete type.
inline size_t dbusCompleteTypeEnd(const std::string& sig, size_t pos)
{
    if (pos >= sig.size()) return sig.size();
    char c = sig[pos];
    if (c == 'a')
        return dbusCompleteTypeEnd(sig, pos + 1);
    if (c == '(' || c == '{')
    {
        char open = c, close = (c == '(') ? ')' : '}';
        int depth = 1;
        size_t i = pos + 1;
        while (i < sig.size() && depth > 0)
        {
            if (sig[i] == open) ++depth;
            else if (sig[i] == close) --depth;
            ++i;
        }
        return i;
    }
    return pos + 1;
}

// ---------------------------------------------------------------------------
// D-Bus little-endian writer (body or header-fields)
// ---------------------------------------------------------------------------
class DBusWriter
{
public:
    std::vector<uint8_t> buf;

    void align(size_t a)
    {
        if (a <= 1) return;
        size_t rem = buf.size() % a;
        if (rem != 0) buf.insert(buf.end(), a - rem, 0);
    }

    void writeByte(uint8_t v) { buf.push_back(v); }

    void writeU16(uint16_t v)
    {
        align(2);
        buf.push_back((uint8_t)(v & 0xFF));
        buf.push_back((uint8_t)((v >> 8) & 0xFF));
    }

    void writeU32(uint32_t v)
    {
        align(4);
        buf.push_back((uint8_t)(v & 0xFF));
        buf.push_back((uint8_t)((v >> 8) & 0xFF));
        buf.push_back((uint8_t)((v >> 16) & 0xFF));
        buf.push_back((uint8_t)((v >> 24) & 0xFF));
    }

    void writeBool(bool v) { writeU32(v ? 1u : 0u); }

    void writeString(const std::string& s)
    {
        writeU32((uint32_t)s.size());
        buf.insert(buf.end(), s.begin(), s.end());
        buf.push_back(0);
    }

    void writeObjPath(const std::string& s) { writeString(s); }

    void writeSignature(const std::string& s)
    {
        buf.push_back((uint8_t)s.size());
        buf.insert(buf.end(), s.begin(), s.end());
        buf.push_back(0);
    }

    // Begin an array whose element alignment is elemAlign.
    // Returns pair {lenPos, dataStartPos}. Finish with endArray().
    struct ArrayMark { size_t lenPos; size_t dataStart; };

    ArrayMark beginArray(size_t elemAlign)
    {
        align(4);
        size_t lenPos = buf.size();
        writeU32(0);
        align(elemAlign);
        return { lenPos, buf.size() };
    }

    void endArray(const ArrayMark& m)
    {
        uint32_t byteLen = (uint32_t)(buf.size() - m.dataStart);
        buf[m.lenPos + 0] = (uint8_t)(byteLen & 0xFF);
        buf[m.lenPos + 1] = (uint8_t)((byteLen >> 8) & 0xFF);
        buf[m.lenPos + 2] = (uint8_t)((byteLen >> 16) & 0xFF);
        buf[m.lenPos + 3] = (uint8_t)((byteLen >> 24) & 0xFF);
    }

    void writeByteArray(const std::vector<uint8_t>& bytes)
    {
        writeU32((uint32_t)bytes.size());
        buf.insert(buf.end(), bytes.begin(), bytes.end());
    }

    // Dict entry helpers for a{sv}
    void writeDictString(const std::string& key, const std::string& val)
    {
        align(8);
        writeString(key);
        writeSignature("s");
        writeString(val);
    }

    void writeDictByte(const std::string& key, uint8_t val)
    {
        align(8);
        writeString(key);
        writeSignature("y");
        writeByte(val);
    }

    void writeDictBool(const std::string& key, bool val)
    {
        align(8);
        writeString(key);
        writeSignature("b");
        writeBool(val);
    }

    void writeDictU16(const std::string& key, uint16_t val)
    {
        align(8);
        writeString(key);
        writeSignature("q");
        writeU16(val);
    }

    void writeDictU32(const std::string& key, uint32_t val)
    {
        align(8);
        writeString(key);
        writeSignature("u");
        writeU32(val);
    }

    void writeDictByteArray(const std::string& key, const std::vector<uint8_t>& bytes)
    {
        align(8);
        writeString(key);
        writeSignature("ay");
        writeByteArray(bytes);
    }
};

// ---------------------------------------------------------------------------
// D-Bus binary reader (handles both 'l' and 'B' endianness)
// ---------------------------------------------------------------------------
class DBusReader
{
public:
    DBusReader(const uint8_t* data, size_t size, bool bigEndian = false)
        : data_(data), size_(size), bigEndian_(bigEndian) {}

    size_t pos() const { return pos_; }
    size_t size() const { return size_; }
    bool ok() const { return ok_; }
    bool atEnd() const { return pos_ >= size_; }

    bool align(size_t a)
    {
        if (!ok_ || a <= 1) return ok_;
        size_t rem = pos_ % a;
        if (rem != 0)
        {
            size_t pad = a - rem;
            if (pos_ + pad > size_) { ok_ = false; return false; }
            pos_ += pad;
        }
        return true;
    }

    uint8_t readByte()
    {
        if (!ok_ || pos_ + 1 > size_) { ok_ = false; return 0; }
        return data_[pos_++];
    }

    uint16_t readU16()
    {
        if (!align(2) || pos_ + 2 > size_) { ok_ = false; return 0; }
        uint16_t v = bigEndian_
            ? (uint16_t)(((uint16_t)data_[pos_] << 8) | data_[pos_ + 1])
            : (uint16_t)(data_[pos_] | ((uint16_t)data_[pos_ + 1] << 8));
        pos_ += 2;
        return v;
    }

    uint32_t readU32()
    {
        if (!align(4) || pos_ + 4 > size_) { ok_ = false; return 0; }
        uint32_t v;
        if (bigEndian_)
            v = ((uint32_t)data_[pos_] << 24) | ((uint32_t)data_[pos_ + 1] << 16) |
                ((uint32_t)data_[pos_ + 2] << 8) | (uint32_t)data_[pos_ + 3];
        else
            v = (uint32_t)data_[pos_] | ((uint32_t)data_[pos_ + 1] << 8) |
                ((uint32_t)data_[pos_ + 2] << 16) | ((uint32_t)data_[pos_ + 3] << 24);
        pos_ += 4;
        return v;
    }

    uint64_t readU64()
    {
        if (!align(8) || pos_ + 8 > size_) { ok_ = false; return 0; }
        uint64_t v = 0;
        if (bigEndian_)
            for (int i = 0; i < 8; ++i) v = (v << 8) | data_[pos_ + (size_t)i];
        else
            for (int i = 0; i < 8; ++i) v |= ((uint64_t)data_[pos_ + (size_t)i] << (8 * i));
        pos_ += 8;
        return v;
    }

    bool readBool() { return readU32() != 0; }

    std::string readString()
    {
        uint32_t len = readU32();
        if (!ok_ || pos_ + len + 1 > size_) { ok_ = false; return {}; }
        std::string s(reinterpret_cast<const char*>(data_ + pos_), len);
        pos_ += len + 1; // skip trailing NUL
        return s;
    }

    std::string readSignature()
    {
        uint8_t len = readByte();
        if (!ok_ || pos_ + len + 1 > size_) { ok_ = false; return {}; }
        std::string s(reinterpret_cast<const char*>(data_ + pos_), len);
        pos_ += len + 1;
        return s;
    }

    std::vector<uint8_t> readByteArray()
    {
        uint32_t len = readU32();
        if (!ok_ || pos_ + len > size_) { ok_ = false; return {}; }
        std::vector<uint8_t> out(data_ + pos_, data_ + pos_ + len);
        pos_ += len;
        return out;
    }

    // Begin reading an array with element alignment elemAlign; returns byte offset of end.
    size_t beginArray(size_t elemAlign)
    {
        uint32_t len = readU32();
        if (!align(elemAlign)) return pos_;
        if (pos_ + len > size_) { ok_ = false; return size_; }
        return pos_ + len;
    }

    bool skipType(const std::string& sig, size_t start = 0)
    {
        if (!ok_ || start >= sig.size()) { ok_ = false; return false; }
        char c = sig[start];
        switch (c)
        {
            case 'y': readByte(); return ok_;
            case 'n': case 'q': readU16(); return ok_;
            case 'b': case 'i': case 'u': case 'h': readU32(); return ok_;
            case 'x': case 't': case 'd': readU64(); return ok_;
            case 's': case 'o': readString(); return ok_;
            case 'g': readSignature(); return ok_;
            case 'v':
            {
                std::string vsig = readSignature();
                if (!ok_ || vsig.empty()) return false;
                return skipType(vsig, 0);
            }
            case 'a':
            {
                if (start + 1 >= sig.size()) { ok_ = false; return false; }
                size_t endPos = beginArray(dbusTypeAlign(sig[start + 1]));
                if (!ok_) return false;
                pos_ = endPos;
                return true;
            }
            case '(':
            case '{':
            {
                if (!align(8)) return false;
                size_t closePos = dbusCompleteTypeEnd(sig, start);
                size_t p = start + 1;
                while (p + 1 < closePos && ok_)
                {
                    if (!skipType(sig, p)) return false;
                    p = dbusCompleteTypeEnd(sig, p);
                }
                return ok_;
            }
            default:
                ok_ = false;
                return false;
        }
    }

private:
    const uint8_t* data_;
    size_t size_;
    size_t pos_ = 0;
    bool bigEndian_ = false;
    bool ok_ = true;
};

// ---------------------------------------------------------------------------
// Decoded D-Bus Message
// ---------------------------------------------------------------------------
struct DBusMessage
{
    uint8_t  type = 0;
    uint8_t  flags = 0;
    bool     bigEndian = false;
    uint32_t serial = 0;
    uint32_t replySerial = 0;
    uint32_t unixFdCount = 0;
    std::string path;
    std::string interfaceName;
    std::string member;
    std::string errorName;
    std::string destination;
    std::string sender;
    std::string signature;
    std::vector<uint8_t> body;
    std::vector<int> fds;

    DBusMessage() = default;
    DBusMessage(DBusMessage&& o) noexcept
        : type(o.type), flags(o.flags), bigEndian(o.bigEndian), serial(o.serial),
          replySerial(o.replySerial), unixFdCount(o.unixFdCount),
          path(std::move(o.path)), interfaceName(std::move(o.interfaceName)),
          member(std::move(o.member)), errorName(std::move(o.errorName)),
          destination(std::move(o.destination)), sender(std::move(o.sender)),
          signature(std::move(o.signature)), body(std::move(o.body)), fds(std::move(o.fds))
    {
        o.fds.clear();
    }
    DBusMessage& operator=(DBusMessage&& o) noexcept
    {
        if (this != &o)
        {
            closeFds();
            type = o.type; flags = o.flags; bigEndian = o.bigEndian; serial = o.serial;
            replySerial = o.replySerial; unixFdCount = o.unixFdCount;
            path = std::move(o.path); interfaceName = std::move(o.interfaceName);
            member = std::move(o.member); errorName = std::move(o.errorName);
            destination = std::move(o.destination); sender = std::move(o.sender);
            signature = std::move(o.signature); body = std::move(o.body);
            fds = std::move(o.fds);
            o.fds.clear();
        }
        return *this;
    }
    DBusMessage(const DBusMessage&) = delete;
    DBusMessage& operator=(const DBusMessage&) = delete;
    ~DBusMessage() { closeFds(); }

    void closeFds()
    {
#ifdef __linux__
        for (int fd : fds) if (fd >= 0) ::close(fd);
#endif
        fds.clear();
    }

    int takeFd(size_t idx = 0)
    {
        if (idx >= fds.size()) return -1;
        int fd = fds[idx];
        fds[idx] = -1;
        return fd;
    }
};

// ---------------------------------------------------------------------------
// D-Bus System Bus Connection
// ---------------------------------------------------------------------------
class DBusClient
{
public:
    using Handler = std::function<void(DBusMessage&)>;

    DBusClient() = default;
    ~DBusClient() { disconnect(); }

    int fd() const { return sockFd_; }
    bool isConnected() const { return sockFd_ >= 0; }
    const std::string& uniqueName() const { return uniqueName_; }
    const std::string& lastError() const { return lastError_; }

    bool connectSystemBus()
    {
#ifdef __linux__
        disconnect();
        lastError_.clear();
        const char* paths[] = { "/run/dbus/system_bus_socket", "/var/run/dbus/system_bus_socket" };
        for (const char* p : paths)
        {
            int s = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
            if (s < 0) continue;
            struct sockaddr_un addr{};
            addr.sun_family = AF_UNIX;
            std::strncpy(addr.sun_path, p, sizeof(addr.sun_path) - 1);
            if (::connect(s, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) == 0)
            {
                sockFd_ = s;
                break;
            }
            ::close(s);
        }
        if (sockFd_ < 0) { lastError_ = "Err:DBusSock"; return false; }

        if (!doSaslAuth())
        {
            lastError_ = "Err:DBusAuth";
            disconnect();
            return false;
        }

        // Send Hello to register on the bus
        DBusMessage reply;
        if (!call("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "Hello",
                  "", {}, reply, 2000))
        {
            lastError_ = "Err:DBusHello";
            disconnect();
            return false;
        }
        DBusReader r(reply.body.data(), reply.body.size(), reply.bigEndian);
        uniqueName_ = r.readString();
        if (!r.ok() || uniqueName_.empty()) { lastError_ = "Err:DBusName"; disconnect(); return false; }
        return true;
#else
        lastError_ = "NotLinux";
        return false;
#endif
    }

    void disconnect()
    {
#ifdef __linux__
        if (sockFd_ >= 0) { ::close(sockFd_); sockFd_ = -1; }
        for (int f : pendingFds_) if (f >= 0) ::close(f);
#endif
        pendingFds_.clear();
        rxBuf_.clear();
        uniqueName_.clear();
    }

    uint32_t sendMethodCall(const std::string& dest, const std::string& path,
                            const std::string& iface, const std::string& member,
                            const std::string& sig, const std::vector<uint8_t>& body,
                            bool noReplyExpected = false)
    {
        uint32_t serial = nextSerial_++;
        std::vector<uint8_t> pkt = buildMessage(kDBusTypeMethodCall, serial, 0,
                                                dest, path, iface, member, "", sig, body,
                                                noReplyExpected ? 0x01u : 0x00u);
        if (!sendAll(pkt.data(), pkt.size())) return 0;
        return serial;
    }

    bool sendMethodReturn(const std::string& dest, uint32_t replySerial,
                          const std::string& sig, const std::vector<uint8_t>& body)
    {
        uint32_t serial = nextSerial_++;
        std::vector<uint8_t> pkt = buildMessage(kDBusTypeMethodReturn, serial, replySerial,
                                                dest, "", "", "", "", sig, body);
        return sendAll(pkt.data(), pkt.size());
    }

    bool sendError(const std::string& dest, uint32_t replySerial,
                   const std::string& errorName, const std::string& text = "")
    {
        uint32_t serial = nextSerial_++;
        DBusWriter w;
        std::string sig;
        if (!text.empty()) { w.writeString(text); sig = "s"; }
        std::vector<uint8_t> pkt = buildMessage(kDBusTypeError, serial, replySerial,
                                                dest, "", "", "", errorName, sig, w.buf);
        return sendAll(pkt.data(), pkt.size());
    }

    // Blocking call with timeout; any signals/incoming method calls that arrive while
    // waiting are dispatched to `onIncoming` (preventing BlueZ call-back deadlocks!).
    bool call(const std::string& dest, const std::string& path,
              const std::string& iface, const std::string& member,
              const std::string& sig, const std::vector<uint8_t>& body,
              DBusMessage& outReply, int timeoutMs = 2000,
              const Handler& onIncoming = nullptr)
    {
#ifdef __linux__
        uint32_t serial = sendMethodCall(dest, path, iface, member, sig, body, false);
        if (serial == 0) return false;

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        while (sockFd_ >= 0)
        {
            // First check already-buffered messages
            DBusMessage msg;
            while (tryPopMessage(msg))
            {
                if ((msg.type == kDBusTypeMethodReturn || msg.type == kDBusTypeError) &&
                    msg.replySerial == serial)
                {
                    outReply = std::move(msg);
                    return outReply.type == kDBusTypeMethodReturn;
                }
                if (onIncoming) onIncoming(msg);
            }

            auto now = std::chrono::steady_clock::now();
            if (now >= deadline) break;
            int remMs = (int)std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
            int step = remMs > 50 ? 50 : (remMs < 1 ? 1 : remMs);

            struct pollfd pfd{};
            pfd.fd = sockFd_;
            pfd.events = POLLIN;
            int r = ::poll(&pfd, 1, step);
            if (r < 0)
            {
                if (errno == EINTR) continue;
                return false;
            }
            if (r == 0) continue;
            if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) return false;
            if (pfd.revents & POLLIN)
            {
                if (!readAvailable()) return false;
            }
        }
#else
        (void)dest; (void)path; (void)iface; (void)member; (void)sig; (void)body;
        (void)outReply; (void)timeoutMs; (void)onIncoming;
#endif
        return false;
    }

    // A call() reply can share a read with subsequent BlueZ signals. Those
    // bytes no longer trigger POLLIN, so also drain them before polling.
    void dispatchBuffered(const Handler& onIncoming)
    {
        DBusMessage msg;
        while (tryPopMessage(msg))
            if (onIncoming) onIncoming(msg);
    }

    // Drain available bytes from socket and dispatch all complete messages.
    bool pumpIncoming(const Handler& onIncoming)
    {
#ifdef __linux__
        if (sockFd_ < 0) return false;
        if (!readAvailable()) return false;
        dispatchBuffered(onIncoming);
        return true;
#else
        (void)onIncoming;
        return false;
#endif
    }

    bool addMatch(const std::string& rule, const Handler& onIncoming = nullptr)
    {
        DBusWriter w;
        w.writeString(rule);
        DBusMessage reply;
        return call("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
                    "AddMatch", "s", w.buf, reply, 1500, onIncoming);
    }

private:
#ifdef __linux__
    bool sendAll(const void* data, size_t len)
    {
        if (sockFd_ < 0) return false;
        const uint8_t* p = static_cast<const uint8_t*>(data);
        size_t sent = 0;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
        while (sent < len)
        {
            ssize_t n = ::send(sockFd_, p + sent, len - sent, MSG_NOSIGNAL);
            if (n < 0)
            {
                if (errno == EINTR) continue;
                if ((errno == EAGAIN || errno == EWOULDBLOCK) && std::chrono::steady_clock::now() < deadline)
                {
                    struct pollfd pfd{sockFd_, POLLOUT, 0};
                    if (::poll(&pfd, 1, 25) >= 0) continue;
                }
                disconnect(); // Do not append a new message to a partial write.
                return false;
            }
            if (n == 0) return false;
            sent += (size_t)n;
        }
        return true;
    }

    bool readLine(std::string& line, int timeoutMs = 2000)
    {
        line.clear();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        while (true)
        {
            auto now = std::chrono::steady_clock::now();
            if (now >= deadline) break;
            int remMs = (int)std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
            int step = remMs > 50 ? 50 : (remMs < 1 ? 1 : remMs);
            struct pollfd pfd{ sockFd_, POLLIN, 0 };
            int r = ::poll(&pfd, 1, step);
            if (r < 0) { if (errno == EINTR) continue; return false; }
            if (r == 0) continue;
            char ch = 0;
            ssize_t n = ::recv(sockFd_, &ch, 1, 0);
            if (n <= 0) return false;
            if (ch == '\n')
            {
                if (!line.empty() && line.back() == '\r') line.pop_back();
                return true;
            }
            line.push_back(ch);
            if (line.size() > 1024) return false;
        }
        return false;
    }

    bool doSaslAuth()
    {
        // Format uid as decimal ASCII, then hex-encode each ASCII byte
        char uidDec[32];
        std::snprintf(uidDec, sizeof(uidDec), "%u", (unsigned)::getuid());
        std::string uidHex;
        static const char kHex[] = "0123456789abcdef";
        for (const char* p = uidDec; *p; ++p)
        {
            uint8_t b = (uint8_t)*p;
            uidHex.push_back(kHex[b >> 4]);
            uidHex.push_back(kHex[b & 0x0F]);
        }

        std::string auth;
        auth.push_back('\0');
        auth += "AUTH EXTERNAL " + uidHex + "\r\n";
        if (!sendAll(auth.data(), auth.size())) return false;

        std::string resp;
        if (!readLine(resp)) return false;
        if (resp.rfind("OK ", 0) != 0)
        {
            // Fallback for dbus-broker / servers expecting empty AUTH EXTERNAL challenge
            const char* retry = "AUTH EXTERNAL\r\n";
            if (!sendAll(retry, std::strlen(retry))) return false;
            if (!readLine(resp)) return false;
            if (resp.rfind("DATA", 0) == 0)
            {
                const char* emptyData = "DATA\r\n";
                if (!sendAll(emptyData, std::strlen(emptyData))) return false;
                if (!readLine(resp)) return false;
            }
            if (resp.rfind("OK ", 0) != 0) return false;
        }

        const char* neg = "NEGOTIATE_UNIX_FD\r\n";
        if (!sendAll(neg, std::strlen(neg))) return false;
        if (!readLine(resp)) return false;
        unixFdAgreed_ = (resp == "AGREE_UNIX_FD");

        const char* begin = "BEGIN\r\n";
        return sendAll(begin, std::strlen(begin));
    }

    bool readAvailable()
    {
        uint8_t tmp[8192];
        char cbuf[CMSG_SPACE(sizeof(int) * 16)];
        struct iovec iov{ tmp, sizeof(tmp) };
        struct msghdr msg{};
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        msg.msg_control = cbuf;
        msg.msg_controllen = sizeof(cbuf);

        ssize_t n = ::recvmsg(sockFd_, &msg, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
        if (n < 0)
        {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return true;
            return false;
        }
        if (n == 0) return false;

        rxBuf_.insert(rxBuf_.end(), tmp, tmp + n);

        for (struct cmsghdr* cm = CMSG_FIRSTHDR(&msg); cm != nullptr; cm = CMSG_NXTHDR(&msg, cm))
        {
            if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS)
            {
                size_t dataLen = cm->cmsg_len - CMSG_LEN(0);
                size_t nfds = dataLen / sizeof(int);
                const int* fds = reinterpret_cast<const int*>(CMSG_DATA(cm));
                for (size_t i = 0; i < nfds; ++i)
                    pendingFds_.push_back(fds[i]);
            }
        }
        return true;
    }
#else
    bool sendAll(const void*, size_t) { return false; }
#endif

    std::vector<uint8_t> buildMessage(uint8_t type, uint32_t serial, uint32_t replySerial,
                                      const std::string& dest, const std::string& path,
                                      const std::string& iface, const std::string& member,
                                      const std::string& errorName, const std::string& sig,
                                      const std::vector<uint8_t>& body,
                                      uint8_t flags = 0)
    {
        DBusWriter w;
        w.writeByte('l');
        w.writeByte(type);
        w.writeByte(flags);
        w.writeByte(1); // protocol version
        w.writeU32((uint32_t)body.size());
        w.writeU32(serial);

        auto arr = w.beginArray(8);
        auto addStrField = [&](uint8_t code, const char* vsig, const std::string& val) {
            if (val.empty()) return;
            w.align(8);
            w.writeByte(code);
            w.writeSignature(vsig);
            if (vsig[0] == 'g') w.writeSignature(val);
            else w.writeString(val);
        };
        addStrField(kDBusFieldPath, "o", path);
        addStrField(kDBusFieldInterface, "s", iface);
        addStrField(kDBusFieldMember, "s", member);
        addStrField(kDBusFieldErrorName, "s", errorName);
        if (replySerial != 0)
        {
            w.align(8);
            w.writeByte(kDBusFieldReplySerial);
            w.writeSignature("u");
            w.writeU32(replySerial);
        }
        addStrField(kDBusFieldDestination, "s", dest);
        addStrField(kDBusFieldSignature, "g", sig);
        w.endArray(arr);

        w.align(8);
        w.buf.insert(w.buf.end(), body.begin(), body.end());
        return w.buf;
    }

    bool tryPopMessage(DBusMessage& out)
    {
        if (rxBuf_.size() < 16) return false;
        bool bigEndian = (rxBuf_[0] == 'B');
        DBusReader hdr(rxBuf_.data(), rxBuf_.size(), bigEndian);
        hdr.readByte(); // endian
        uint8_t type = hdr.readByte();
        uint8_t flags = hdr.readByte();
        hdr.readByte(); // version
        uint32_t bodyLen = hdr.readU32();
        uint32_t serial = hdr.readU32();
        uint32_t fieldsLen = hdr.readU32();
        if (!hdr.ok()) return false;

        size_t fieldsStart = 16;
        size_t bodyStart = fieldsStart + fieldsLen;
        size_t pad = (8 - (bodyStart % 8)) % 8;
        size_t totalLen = bodyStart + pad + bodyLen;
        if (rxBuf_.size() < totalLen) return false;

        DBusMessage msg;
        msg.type = type;
        msg.flags = flags;
        msg.bigEndian = bigEndian;
        msg.serial = serial;

        // Parse header fields array a(yv)
        DBusReader fr2(rxBuf_.data(), fieldsStart + fieldsLen, bigEndian);
        // Move position to 16 via fixed reads
        for (int i = 0; i < 4; ++i) fr2.readU32();
        while (fr2.pos() < fieldsStart + fieldsLen && fr2.ok())
        {
            if (!fr2.align(8)) break;
            if (fr2.pos() >= fieldsStart + fieldsLen) break;
            uint8_t code = fr2.readByte();
            std::string vsig = fr2.readSignature();
            switch (code)
            {
                case kDBusFieldPath:        msg.path = fr2.readString(); break;
                case kDBusFieldInterface:   msg.interfaceName = fr2.readString(); break;
                case kDBusFieldMember:      msg.member = fr2.readString(); break;
                case kDBusFieldErrorName:   msg.errorName = fr2.readString(); break;
                case kDBusFieldReplySerial: msg.replySerial = fr2.readU32(); break;
                case kDBusFieldDestination: msg.destination = fr2.readString(); break;
                case kDBusFieldSender:      msg.sender = fr2.readString(); break;
                case kDBusFieldSignature:   msg.signature = fr2.readSignature(); break;
                case kDBusFieldUnixFds:     msg.unixFdCount = fr2.readU32(); break;
                default:
                    fr2.skipType(vsig, 0);
                    break;
            }
        }

        if (bodyLen > 0)
            msg.body.assign(rxBuf_.begin() + (ptrdiff_t)(bodyStart + pad),
                            rxBuf_.begin() + (ptrdiff_t)totalLen);

        for (uint32_t i = 0; i < msg.unixFdCount && !pendingFds_.empty(); ++i)
        {
            msg.fds.push_back(pendingFds_.front());
            pendingFds_.pop_front();
        }

        rxBuf_.erase(rxBuf_.begin(), rxBuf_.begin() + (ptrdiff_t)totalLen);
        out = std::move(msg);
        return true;
    }

    int sockFd_ = -1;
#ifdef __linux__
    bool unixFdAgreed_ = false;
#endif
    uint32_t nextSerial_ = 1;
    std::string uniqueName_;
    std::string lastError_;
    std::vector<uint8_t> rxBuf_;
    std::deque<int> pendingFds_;
};

} // namespace bts

#endif // BT_SAMPLER_DBUS_CLIENT_H
