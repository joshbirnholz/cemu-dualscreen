#include "core/external_frame_link.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>

#if defined(__linux__) || defined(_WIN32)

#include <errno.h>
#include <atomic>
#include <cstdio>
#include <cstdlib>

#if defined(_WIN32)
// Windows has no file descriptors to pass and, before 1803 and under Wine,
// no Unix sockets: the link is a TCP connection on the loopback address,
// whose port the consumer writes into the file at the "socket path", and the
// shared memory a named file mapping whose name goes over it first.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#undef near
#undef far
#undef interface
#if defined(_MSC_VER)
#pragma comment(lib, "ws2_32.lib")
#endif
#else
#include <fcntl.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#if defined(__ANDROID__)
#include <sys/syscall.h>
#endif
#endif

namespace ds {
namespace {

// --- the few socket calls, the same on both ---------------------------------

#if defined(_WIN32)
using LinkPollFd = WSAPOLLFD;
constexpr short kLinkReadable = POLLRDNORM;
constexpr short kLinkWritable = POLLWRNORM;

void start_winsock() {
    static const bool started = [] {
        WSADATA data{};
        return ::WSAStartup(MAKEWORD(2, 2), &data) == 0;
    }();
    (void)started;
}

int link_poll(LinkPollFd* fds, int count, int milliseconds) {
    return ::WSAPoll(fds, static_cast<ULONG>(count), milliseconds);
}

long long link_send(int fd, const uint8_t* data, std::size_t size) {
    const int chunk = static_cast<int>(std::min<std::size_t>(size, 1u << 30));
    return ::send(static_cast<SOCKET>(fd), reinterpret_cast<const char*>(data), chunk, 0);
}

// The sockets here are non-blocking whenever this is called.
long long link_receive_now(int fd, uint8_t* data, std::size_t size) {
    return ::recv(static_cast<SOCKET>(fd), reinterpret_cast<char*>(data), static_cast<int>(size), 0);
}

void link_close(int fd) { ::closesocket(static_cast<SOCKET>(fd)); }

void link_non_blocking(int fd) {
    u_long on = 1;
    ::ioctlsocket(static_cast<SOCKET>(fd), FIONBIO, &on);
}

// The last call's error as the errno value it means, so that the checks
// below read the same on both.
int link_error() {
    switch (::WSAGetLastError()) {
        case WSAEWOULDBLOCK: return EWOULDBLOCK;
        case WSAEINTR: return EINTR;
        default: return EIO;
    }
}

std::string link_error_text() {
    const DWORD code = ::GetLastError();
    char* text = nullptr;
    const DWORD length = ::FormatMessageA(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
                                              FORMAT_MESSAGE_IGNORE_INSERTS,
                                          nullptr, code, 0, reinterpret_cast<char*>(&text), 0, nullptr);
    std::string out = length > 0 && text != nullptr ? std::string(text, length) : std::string();
    if (text != nullptr) ::LocalFree(text);
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r' || out.back() == '.')) out.pop_back();
    return out.empty() ? "error " + std::to_string(code) : out;
}

std::wstring wide_path(const std::string& path) {
    if (path.empty()) return std::wstring();
    const int length = ::MultiByteToWideChar(CP_UTF8, 0, path.data(), static_cast<int>(path.size()), nullptr, 0);
    std::wstring out(static_cast<std::size_t>(length > 0 ? length : 0), L'\0');
    if (length > 0) {
        ::MultiByteToWideChar(CP_UTF8, 0, path.data(), static_cast<int>(path.size()), out.data(), length);
    }
    return out;
}

void remove_link_path(const std::string& path) { ::DeleteFileW(wide_path(path).c_str()); }

// Small, and sent the moment they are written: the link's own messages are
// a few bytes each, and each one is waited for.
void link_no_delay(int fd) {
    BOOL on = TRUE;
    ::setsockopt(static_cast<SOCKET>(fd), IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&on),
                 sizeof(on));
}
#else
using LinkPollFd = pollfd;
constexpr short kLinkReadable = POLLIN;
constexpr short kLinkWritable = POLLOUT;

int link_poll(LinkPollFd* fds, int count, int milliseconds) {
    return ::poll(fds, static_cast<nfds_t>(count), milliseconds);
}

long long link_send(int fd, const uint8_t* data, std::size_t size) {
    return ::send(fd, data, size, MSG_NOSIGNAL);
}

long long link_receive_now(int fd, uint8_t* data, std::size_t size) {
    return ::recv(fd, data, size, MSG_DONTWAIT);
}

void link_close(int fd) { ::close(fd); }

void link_non_blocking(int fd) { ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL, 0) | O_NONBLOCK); }

int link_error() { return errno; }

std::string link_error_text() { return std::strerror(errno); }

void remove_link_path(const std::string& path) { ::unlink(path.c_str()); }
#endif

// Message framing on the socket: a kind and a length, then that many bytes.
// The same shape the network protocol uses, for the same reason -- a stream
// carries no boundaries of its own.
constexpr std::size_t kHeaderBytes = 5;

void put_u32(std::vector<uint8_t>& out, uint32_t value) {
    out.push_back(static_cast<uint8_t>(value & 0xFFu));
    out.push_back(static_cast<uint8_t>((value >> 8) & 0xFFu));
    out.push_back(static_cast<uint8_t>((value >> 16) & 0xFFu));
    out.push_back(static_cast<uint8_t>((value >> 24) & 0xFFu));
}

uint32_t read_u32(const uint8_t* data) {
    return static_cast<uint32_t>(data[0]) | (static_cast<uint32_t>(data[1]) << 8) |
           (static_cast<uint32_t>(data[2]) << 16) | (static_cast<uint32_t>(data[3]) << 24);
}

void put_u16(std::vector<uint8_t>& out, uint16_t value) {
    out.push_back(static_cast<uint8_t>(value & 0xFFu));
    out.push_back(static_cast<uint8_t>((value >> 8) & 0xFFu));
}

uint16_t read_u16(const uint8_t* data) {
    return static_cast<uint16_t>(static_cast<uint16_t>(data[0]) |
                                 (static_cast<uint16_t>(data[1]) << 8));
}

// A float goes as its own IEEE-754 bits, little-endian like the integers
// above. Exact rather than scaled into a fixed-point integer: what these
// carry is a raw sensor reading whose useful range is the sensor's business,
// and both ends of this link are built by the same compiler family for the
// same machine anyway.
void put_f32(std::vector<uint8_t>& out, float value) {
    uint32_t bits = 0;
    static_assert(sizeof(bits) == sizeof(value), "a float is not four bytes here");
    std::memcpy(&bits, &value, sizeof(bits));
    put_u32(out, bits);
}

float read_f32(const uint8_t* data) {
    const uint32_t bits = read_u32(data);
    float value = 0.0f;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

// The pad, as 46 bytes: 17 of buttons, sticks and touch, then 29 of how the
// thing is being held (see ExternalMotion). Written out here rather than
// memcpy'd from the struct so that the two ends agree on the bytes rather
// than on a compiler's padding.
constexpr std::size_t kInputBytes = 46;

void put_input(std::vector<uint8_t>& out, const ExternalInput& input) {
    put_u32(out, input.buttons);
    put_u16(out, static_cast<uint16_t>(input.left_x));
    put_u16(out, static_cast<uint16_t>(input.left_y));
    put_u16(out, static_cast<uint16_t>(input.right_x));
    put_u16(out, static_cast<uint16_t>(input.right_y));
    out.push_back(input.touching ? 1u : 0u);
    put_u16(out, input.touch_x);
    put_u16(out, input.touch_y);
    out.push_back(input.motion.present ? 1u : 0u);
    put_f32(out, input.motion.gyro_x);
    put_f32(out, input.motion.gyro_y);
    put_f32(out, input.motion.gyro_z);
    put_f32(out, input.motion.accel_x);
    put_f32(out, input.motion.accel_y);
    put_f32(out, input.motion.accel_z);
    put_u32(out, input.motion.sampled_us);
}

ExternalInput read_input(const uint8_t* data) {
    ExternalInput input;
    input.buttons = read_u32(data);
    input.left_x = static_cast<int16_t>(read_u16(data + 4));
    input.left_y = static_cast<int16_t>(read_u16(data + 6));
    input.right_x = static_cast<int16_t>(read_u16(data + 8));
    input.right_y = static_cast<int16_t>(read_u16(data + 10));
    input.touching = data[12] != 0;
    input.touch_x = read_u16(data + 13);
    input.touch_y = read_u16(data + 15);
    input.motion.present = data[17] != 0;
    input.motion.gyro_x = read_f32(data + 18);
    input.motion.gyro_y = read_f32(data + 22);
    input.motion.gyro_z = read_f32(data + 26);
    input.motion.accel_x = read_f32(data + 30);
    input.motion.accel_y = read_f32(data + 34);
    input.motion.accel_z = read_f32(data + 38);
    input.motion.sampled_us = read_u32(data + 42);
    return input;
}

void frame_message(ExternalControl kind, const std::vector<uint8_t>& body,
                   std::vector<uint8_t>& out) {
    out.clear();
    out.push_back(static_cast<uint8_t>(kind));
    put_u32(out, static_cast<uint32_t>(body.size()));
    out.insert(out.end(), body.begin(), body.end());
}

// Waits for the socket to accept more bytes, the write-side twin of
// wait_readable below. Bounded for the same reason wait_readable is: a
// consumer that has genuinely stopped draining should fail this send rather
// than hang whoever called it forever.
bool wait_writable(int fd, int milliseconds) {
    LinkPollFd waiting{};
    waiting.fd = fd;
    waiting.events = kLinkWritable;
    int ready = 0;
    do {
        ready = link_poll(&waiting, 1, milliseconds);
    } while (ready < 0 && link_error() == EINTR);
    return ready > 0;
}

bool write_all(int fd, const uint8_t* data, std::size_t size) {
    std::size_t sent = 0;
    while (sent < size) {
        const long long wrote = link_send(fd, data + sent, size - sent);
        if (wrote > 0) {
            sent += static_cast<std::size_t>(wrote);
            continue;
        }
        if (wrote < 0 && link_error() == EINTR) {
            continue;
        }
        if (wrote < 0 && (link_error() == EAGAIN || link_error() == EWOULDBLOCK)) {
            // The kernel's send buffer is full, not gone -- wait for room
            // rather than spinning a whole CPU core retrying send() until
            // there is some, which is what this did before. That spin was
            // self-defeating on a single machine running both ends of the
            // link: it stole CPU time from the very process that would have
            // drained the socket and freed the buffer, which made the
            // backlog worse rather than riding it out, and did so while
            // holding DualscreenSession's own lock -- which is why a single
            // slow moment here was able to stall the render thread too.
            if (!wait_writable(fd, 100)) {
                return false;
            }
            continue;
        }
        return false;
    }
    return true;
}

// The producer's twin of write_all for Frame and Audio: messages that arrive
// continuously, where the next one coming right behind makes a dropped one
// unnoticeable, but waiting for one blocks whichever thread is producing the
// game's picture and sound. That thread is Cemu's own render loop, so a slow
// consumer must never be able to hold it up -- the whole reason the shared
// memory this same call announces was designed to never wait, back in
// VulkanRendererDualscreen.cpp. A blocking send() here would have undone
// that even after the busy-spin above was fixed to a proper wait, since a
// bounded wait is still a wait sitting on the same thread.
//
// Only a message that has not sent any bytes yet is safe to drop outright:
// these are framed with a length prefix, so abandoning one partway through
// would leave the consumer's parser expecting bytes that are never coming,
// corrupting every message after it for the rest of the session. A write
// already in progress is therefore still finished, bounded the same way
// write_all is, rather than left to tear the stream.
//
// `out_sent`, when given, says whether this actually reached the wire --
// distinct from the return value, which only reports whether the connection
// is still alive. A caller with its own "only send what changed" state (see
// send_input()) needs this to tell a genuine delivery from a drop; otherwise
// a dropped update would be mistaken for a delivered one and never retried.
bool write_best_effort(int fd, const uint8_t* data, std::size_t size, bool* out_sent = nullptr) {
    if (out_sent != nullptr) *out_sent = false;
    std::size_t sent = 0;
    while (sent < size) {
        const long long wrote = link_send(fd, data + sent, size - sent);
        if (wrote > 0) {
            sent += static_cast<std::size_t>(wrote);
            continue;
        }
        if (wrote < 0 && link_error() == EINTR) {
            continue;
        }
        if (wrote < 0 && (link_error() == EAGAIN || link_error() == EWOULDBLOCK)) {
            if (sent == 0) {
                return true;  // nothing committed to the stream yet: drop it and move on
            }
            if (!wait_writable(fd, 100)) {
                return false;
            }
            continue;
        }
        return false;
    }
    if (out_sent != nullptr) *out_sent = true;
    return true;
}

// Reads whatever is there without waiting. False means the far end has gone.
bool drain_socket(int fd, std::vector<uint8_t>& inbox, bool& closed) {
    closed = false;
    uint8_t buffer[16384];
    while (true) {
        const long long got = link_receive_now(fd, buffer, sizeof(buffer));
        if (got > 0) {
            inbox.insert(inbox.end(), buffer, buffer + got);
            continue;
        }
        if (got == 0) {
            closed = true;
            return true;
        }
        const int code = link_error();
        if (code == EAGAIN || code == EWOULDBLOCK) {
            return true;
        }
        if (code == EINTR) {
            continue;
        }
        return false;
    }
}

bool take_message(std::vector<uint8_t>& inbox, ExternalControl& kind,
                  std::vector<uint8_t>& body) {
    if (inbox.size() < kHeaderBytes) {
        return false;
    }
    const uint32_t length = read_u32(inbox.data() + 1);
    if (inbox.size() < kHeaderBytes + length) {
        return false;
    }
    kind = static_cast<ExternalControl>(inbox[0]);
    body.assign(inbox.begin() + kHeaderBytes, inbox.begin() + kHeaderBytes + length);
    inbox.erase(inbox.begin(), inbox.begin() + kHeaderBytes + length);
    return true;
}

// Waits, but not for ever: a consumer that died between listening and accepting
// would otherwise leave the producer hanging on a handshake nobody will finish.
bool wait_readable(int fd, int milliseconds) {
    LinkPollFd waiting{};
    waiting.fd = fd;
    waiting.events = kLinkReadable;
    int ready = 0;
    do {
        ready = link_poll(&waiting, 1, milliseconds);
    } while (ready < 0 && link_error() == EINTR);
    return ready > 0;
}

#if defined(_WIN32)
// The shared memory's name and size, as the first thing on the link: an 'M',
// the size in bytes, the name's length and the name.
bool send_memory_name(int socket_fd, const std::string& name, std::size_t bytes) {
    std::vector<uint8_t> out;
    out.push_back('M');
    put_u32(out, static_cast<uint32_t>(bytes));
    put_u16(out, static_cast<uint16_t>(name.size()));
    out.insert(out.end(), name.begin(), name.end());
    return write_all(socket_fd, out.data(), out.size());
}

// Exactly `size` bytes, waiting at most five seconds for each part of them.
bool read_exactly(int socket_fd, uint8_t* data, std::size_t size) {
    std::size_t got = 0;
    while (got < size) {
        if (!wait_readable(socket_fd, 5000)) return false;
        const int read = ::recv(static_cast<SOCKET>(socket_fd), reinterpret_cast<char*>(data + got),
                                static_cast<int>(size - got), 0);
        if (read <= 0) {
            if (read < 0 && (link_error() == EWOULDBLOCK || link_error() == EINTR)) continue;
            return false;
        }
        got += static_cast<std::size_t>(read);
    }
    return true;
}

bool receive_memory_name(int socket_fd, std::string& out_name, std::size_t& out_bytes) {
    uint8_t head[7] = {};
    if (!read_exactly(socket_fd, head, sizeof(head)) || head[0] != 'M') return false;
    out_bytes = read_u32(head + 1);
    std::string name(read_u16(head + 5), '\0');
    if (name.empty() || !read_exactly(socket_fd, reinterpret_cast<uint8_t*>(name.data()), name.size())) {
        return false;
    }
    out_name = std::move(name);
    return true;
}

// A name no other session on this machine is using.
std::string new_memory_name() {
    static std::atomic<unsigned> counter{0};
    return "Local\\dualscreen-frames-" + std::to_string(::GetCurrentProcessId()) + "-" +
           std::to_string(counter.fetch_add(1)) + "-" + std::to_string(::GetTickCount64());
}

// Listens on a port of the loopback address and says which in the file at
// `path`, which a producer reads to find it.
int listen_at(const std::string& path, std::string* error) {
    start_winsock();
    const SOCKET listener = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listener == INVALID_SOCKET) {
        if (error != nullptr) *error = "no socket: " + link_error_text();
        return -1;
    }
    const int fd = static_cast<int>(listener);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    int length = sizeof(address);
    if (::bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 ||
        ::getsockname(listener, reinterpret_cast<sockaddr*>(&address), &length) != 0 ||
        ::listen(listener, 1) != 0) {
        if (error != nullptr) *error = "could not listen: " + link_error_text();
        link_close(fd);
        return -1;
    }
    link_non_blocking(fd);
    FILE* file = ::_wfopen(wide_path(path).c_str(), L"wb");
    const std::string port = std::to_string(ntohs(address.sin_port)) + "\n";
    const bool written = file != nullptr && std::fwrite(port.data(), 1, port.size(), file) == port.size();
    if (file != nullptr) std::fclose(file);
    if (!written) {
        if (error != nullptr) *error = "could not claim " + path;
        link_close(fd);
        return -1;
    }
    return fd;
}

int connect_to(const std::string& path, std::string* error) {
    start_winsock();
    FILE* file = ::_wfopen(wide_path(path).c_str(), L"rb");
    char text[32] = {};
    const std::size_t length = file != nullptr ? std::fread(text, 1, sizeof(text) - 1, file) : 0;
    if (file != nullptr) std::fclose(file);
    const long port = length > 0 ? std::strtol(text, nullptr, 10) : 0;
    if (port <= 0 || port > 65535) {
        if (error != nullptr) *error = "nothing is listening on " + path;
        return -1;
    }
    const SOCKET socket = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (socket == INVALID_SOCKET) {
        if (error != nullptr) *error = "no socket: " + link_error_text();
        return -1;
    }
    const int fd = static_cast<int>(socket);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(static_cast<u_short>(port));
    if (::connect(socket, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
        if (error != nullptr) *error = "nothing is listening on " + path + ": " + link_error_text();
        link_close(fd);
        return -1;
    }
    link_no_delay(fd);
    return fd;
}

// The next producer waiting, or -1 with `waiting` set when there is none yet.
int accept_from(int listen_fd, bool& waiting) {
    const SOCKET socket = ::accept(static_cast<SOCKET>(listen_fd), nullptr, nullptr);
    if (socket == INVALID_SOCKET) {
        waiting = link_error() == EWOULDBLOCK || link_error() == EINTR;
        return -1;
    }
    const int fd = static_cast<int>(socket);
    link_non_blocking(fd);
    link_no_delay(fd);
    return fd;
}
#else
// The shared memory travels as a file descriptor rather than a name. Nothing is
// left in the filesystem for a crash to strand, and two sessions on one machine
// cannot find each other's buffers.
bool send_fd(int socket_fd, int payload_fd) {
    char body = 'M';
    iovec io{};
    io.iov_base = &body;
    io.iov_len = 1;

    char control[CMSG_SPACE(sizeof(int))] = {0};
    msghdr message{};
    message.msg_iov = &io;
    message.msg_iovlen = 1;
    message.msg_control = control;
    message.msg_controllen = sizeof(control);

    cmsghdr* header = CMSG_FIRSTHDR(&message);
    header->cmsg_level = SOL_SOCKET;
    header->cmsg_type = SCM_RIGHTS;
    header->cmsg_len = CMSG_LEN(sizeof(int));
    std::memcpy(CMSG_DATA(header), &payload_fd, sizeof(int));

    return ::sendmsg(socket_fd, &message, MSG_NOSIGNAL) == 1;
}


bool receive_fd(int socket_fd, int& out_fd) {
    if (!wait_readable(socket_fd, 5000)) {
        return false;
    }
    char body = 0;
    iovec io{};
    io.iov_base = &body;
    io.iov_len = 1;

    char control[CMSG_SPACE(sizeof(int))] = {0};
    msghdr message{};
    message.msg_iov = &io;
    message.msg_iovlen = 1;
    message.msg_control = control;
    message.msg_controllen = sizeof(control);

    ssize_t got = 0;
    do {
        got = ::recvmsg(socket_fd, &message, 0);
    } while (got < 0 && errno == EINTR);
    if (got != 1) {
        return false;
    }
    for (cmsghdr* header = CMSG_FIRSTHDR(&message); header != nullptr;
         header = CMSG_NXTHDR(&message, header)) {
        if (header->cmsg_level == SOL_SOCKET && header->cmsg_type == SCM_RIGHTS) {
            std::memcpy(&out_fd, CMSG_DATA(header), sizeof(int));
            return true;
        }
    }
    return false;
}

bool bind_unix(int fd, const std::string& path, std::string* error) {
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    if (path.size() + 1 > sizeof(address.sun_path)) {
        if (error != nullptr) *error = "that socket path is too long: " + path;
        return false;
    }
    std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
    return ::bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0;
}

// A Unix socket listening at `path`.
int listen_at(const std::string& path, std::string* error) {
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) {
        if (error != nullptr) *error = std::string("no socket: ") + std::strerror(errno);
        return -1;
    }
    // A path left behind by a crash is not a reason to refuse to start.
    ::unlink(path.c_str());
    if (!bind_unix(fd, path, error)) {
        if (error != nullptr && error->empty()) {
            *error = "could not claim " + path + ": " + std::strerror(errno);
        }
        ::close(fd);
        return -1;
    }
    if (::listen(fd, 1) != 0) {
        if (error != nullptr) *error = std::string("could not listen: ") + std::strerror(errno);
        ::close(fd);
        return -1;
    }
    return fd;
}

int connect_to(const std::string& path, std::string* error) {
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        if (error != nullptr) *error = std::string("no socket: ") + std::strerror(errno);
        return -1;
    }
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    if (path.size() + 1 > sizeof(address.sun_path)) {
        if (error != nullptr) *error = "that socket path is too long";
        ::close(fd);
        return -1;
    }
    std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
        if (error != nullptr) {
            *error = "nothing is listening on " + path + ": " + std::strerror(errno);
        }
        ::close(fd);
        return -1;
    }
    return fd;
}

int accept_from(int listen_fd, bool& waiting) {
    const int fd = ::accept4(listen_fd, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
    if (fd < 0) waiting = errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
    return fd;
}
#endif

// Reads a message body front to back, and goes on answering zeros and empty
// strings once it has run past the end, so one check of `ok` at the end
// covers every read: a short body from a confused peer is dropped whole
// rather than half believed.
struct BodyReader {
    const std::vector<uint8_t>& body;
    std::size_t at = 0;
    bool ok = true;

    bool has(std::size_t bytes) {
        if (ok && body.size() - at < bytes) ok = false;
        return ok;
    }
    uint8_t u8() { return has(1) ? body[at++] : 0u; }
    uint16_t u16() {
        if (!has(2)) return 0u;
        const uint16_t value = read_u16(body.data() + at);
        at += 2;
        return value;
    }
    uint32_t u32() {
        if (!has(4)) return 0u;
        const uint32_t value = read_u32(body.data() + at);
        at += 4;
        return value;
    }
    std::string text() {
        const uint32_t length = u32();
        if (!has(length)) return std::string();
        std::string value(reinterpret_cast<const char*>(body.data() + at), length);
        at += length;
        return value;
    }
};

void put_text(std::vector<uint8_t>& out, const std::string& text) {
    put_u32(out, static_cast<uint32_t>(text.size()));
    out.insert(out.end(), text.begin(), text.end());
}

// No real game has more than a few dozen packs, or a pack more than a few
// dozen presets; far past that is a peer that has lost its place.
constexpr uint32_t kMaxGraphicPacks = 4096;
constexpr uint32_t kMaxGraphicPackItems = 1024;

void put_graphic_packs(std::vector<uint8_t>& out, const std::vector<ExternalGraphicPack>& packs) {
    put_u32(out, static_cast<uint32_t>(std::min<std::size_t>(packs.size(), kMaxGraphicPacks)));
    for (std::size_t index = 0; index < packs.size() && index < kMaxGraphicPacks; ++index) {
        const ExternalGraphicPack& pack = packs[index];
        put_text(out, pack.id);
        put_text(out, pack.path);
        put_text(out, pack.name);
        put_text(out, pack.description);
        out.push_back(static_cast<uint8_t>((pack.enabled ? 1u : 0u) | (pack.restart_needed ? 2u : 0u)));
        const std::size_t choices = std::min<std::size_t>(pack.choices.size(), kMaxGraphicPackItems);
        put_u16(out, static_cast<uint16_t>(choices));
        for (std::size_t c = 0; c < choices; ++c) {
            const ExternalGraphicPack::Choice& choice = pack.choices[c];
            put_text(out, choice.category);
            const std::size_t presets = std::min<std::size_t>(choice.presets.size(), kMaxGraphicPackItems);
            put_u16(out, static_cast<uint16_t>(presets));
            for (std::size_t p = 0; p < presets; ++p) put_text(out, choice.presets[p]);
            const bool chosen = choice.active >= 0 && static_cast<std::size_t>(choice.active) < presets;
            put_u16(out, chosen ? static_cast<uint16_t>(choice.active) : 0xFFFFu);
        }
    }
}

bool read_graphic_packs(const std::vector<uint8_t>& body, std::vector<ExternalGraphicPack>& out) {
    BodyReader reader{body};
    const uint32_t count = reader.u32();
    if (count > kMaxGraphicPacks) return false;
    std::vector<ExternalGraphicPack> packs;
    for (uint32_t index = 0; index < count && reader.ok; ++index) {
        ExternalGraphicPack pack;
        pack.id = reader.text();
        pack.path = reader.text();
        pack.name = reader.text();
        pack.description = reader.text();
        const uint8_t flags = reader.u8();
        pack.enabled = (flags & 1u) != 0u;
        pack.restart_needed = (flags & 2u) != 0u;
        const uint16_t choices = reader.u16();
        if (choices > kMaxGraphicPackItems) return false;
        for (uint16_t c = 0; c < choices && reader.ok; ++c) {
            ExternalGraphicPack::Choice choice;
            choice.category = reader.text();
            const uint16_t presets = reader.u16();
            if (presets > kMaxGraphicPackItems) return false;
            for (uint16_t p = 0; p < presets && reader.ok; ++p) choice.presets.push_back(reader.text());
            const uint16_t active = reader.u16();
            choice.active = active < presets ? static_cast<int>(active) : -1;
            pack.choices.push_back(std::move(choice));
        }
        packs.push_back(std::move(pack));
    }
    if (!reader.ok) return false;
    out = std::move(packs);
    return true;
}

void put_options(std::vector<uint8_t>& out, const std::vector<ExternalOption>& options) {
    const std::size_t count = std::min<std::size_t>(options.size(), kMaxGraphicPackItems);
    put_u32(out, static_cast<uint32_t>(count));
    for (std::size_t index = 0; index < count; ++index) {
        const ExternalOption& option = options[index];
        put_text(out, option.id);
        put_text(out, option.label);
        out.push_back(option.restart_needed ? 1u : 0u);
        const std::size_t choices = std::min<std::size_t>(option.choices.size(), kMaxGraphicPackItems);
        put_u16(out, static_cast<uint16_t>(choices));
        for (std::size_t c = 0; c < choices; ++c) put_text(out, option.choices[c]);
        const bool chosen = option.active >= 0 && static_cast<std::size_t>(option.active) < choices;
        put_u16(out, chosen ? static_cast<uint16_t>(option.active) : 0xFFFFu);
    }
    // Each one's default after them all, so a consumer that predates them
    // reads the list as it always did.
    for (std::size_t index = 0; index < count; ++index) {
        const ExternalOption& option = options[index];
        const bool has_default = option.default_choice >= 0 &&
                                 static_cast<std::size_t>(option.default_choice) < option.choices.size();
        put_u16(out, has_default ? static_cast<uint16_t>(option.default_choice) : 0xFFFFu);
    }
    // Then each one's flags, after those for the same reason: 1 for one not
    // available just now, 2 for a slider.
    for (std::size_t index = 0; index < count; ++index) {
        const ExternalOption& option = options[index];
        out.push_back(static_cast<uint8_t>((option.available ? 0u : 1u) | (option.slider ? 2u : 0u)));
    }
}

bool read_options(const std::vector<uint8_t>& body, std::vector<ExternalOption>& out) {
    BodyReader reader{body};
    const uint32_t count = reader.u32();
    if (count > kMaxGraphicPackItems) return false;
    std::vector<ExternalOption> options;
    for (uint32_t index = 0; index < count && reader.ok; ++index) {
        ExternalOption option;
        option.id = reader.text();
        option.label = reader.text();
        option.restart_needed = reader.u8() != 0u;
        const uint16_t choices = reader.u16();
        if (choices > kMaxGraphicPackItems) return false;
        for (uint16_t c = 0; c < choices && reader.ok; ++c) option.choices.push_back(reader.text());
        const uint16_t active = reader.u16();
        option.active = active < choices ? static_cast<int>(active) : -1;
        options.push_back(std::move(option));
    }
    if (!reader.ok) return false;
    if (body.size() - reader.at >= options.size() * 2) {
        for (ExternalOption& option : options) {
            const uint16_t fallback = reader.u16();
            option.default_choice =
                fallback < option.choices.size() ? static_cast<int>(fallback) : -1;
        }
    }
    if (body.size() - reader.at >= options.size()) {
        for (ExternalOption& option : options) {
            const uint8_t flags = reader.u8();
            option.available = (flags & 1u) == 0u;
            option.slider = (flags & 2u) != 0u;
        }
    }
    out = std::move(options);
    return true;
}

// No game's dialog says more than a screenful, or offers more than a couple
// of buttons; far past that is a peer that has lost its place.
constexpr uint32_t kMaxDialogText = 64 * 1024;
constexpr uint8_t kMaxDialogButtons = 8;

void put_game_dialog(std::vector<uint8_t>& out, const ExternalGameDialog& dialog) {
    out.push_back(static_cast<uint8_t>(dialog.kind));
    put_u32(out, dialog.serial);
    put_text(out, dialog.title);
    put_text(out, dialog.text);
    const std::size_t buttons = std::min<std::size_t>(dialog.buttons.size(), kMaxDialogButtons);
    out.push_back(static_cast<uint8_t>(buttons));
    for (std::size_t index = 0; index < buttons; ++index) put_text(out, dialog.buttons[index]);
    put_u32(out, dialog.max_length);
}

// No one pairs more Wii Remotes than a Wii U's players, and twice that is a
// peer that has lost its place.
constexpr uint8_t kMaxRealWiimotes = 16;
constexpr std::size_t kRealWiimoteBytes = 14;

void put_real_wiimotes(std::vector<uint8_t>& out, const std::vector<ExternalRealWiimote>& wiimotes) {
    const std::size_t count = std::min<std::size_t>(wiimotes.size(), kMaxRealWiimotes);
    out.push_back(static_cast<uint8_t>(count));
    for (std::size_t index = 0; index < count; ++index) {
        const ExternalRealWiimote& wiimote = wiimotes[index];
        put_u32(out, wiimote.id);
        out.push_back(static_cast<uint8_t>(wiimote.attachment));
        out.push_back(wiimote.motion_plus ? 1u : 0u);
        put_u32(out, wiimote.buttons);
        put_u16(out, static_cast<uint16_t>(wiimote.stick_x));
        put_u16(out, static_cast<uint16_t>(wiimote.stick_y));
    }
}

bool read_real_wiimotes(const std::vector<uint8_t>& body, std::vector<ExternalRealWiimote>& out) {
    if (body.empty() || body[0] > kMaxRealWiimotes) return false;
    const std::size_t count = body[0];
    if (body.size() < 1 + count * kRealWiimoteBytes) return false;
    std::vector<ExternalRealWiimote> wiimotes;
    const uint8_t* at = body.data() + 1;
    for (std::size_t index = 0; index < count; ++index, at += kRealWiimoteBytes) {
        ExternalRealWiimote wiimote;
        wiimote.id = read_u32(at);
        wiimote.attachment = at[4] <= static_cast<uint8_t>(ExternalRealWiimote::Attachment::Classic)
                                 ? static_cast<ExternalRealWiimote::Attachment>(at[4])
                                 : ExternalRealWiimote::Attachment::None;
        wiimote.motion_plus = at[5] != 0u;
        wiimote.buttons = read_u32(at + 6);
        wiimote.stick_x = static_cast<int16_t>(read_u16(at + 10));
        wiimote.stick_y = static_cast<int16_t>(read_u16(at + 12));
        if (wiimote.id != 0u) wiimotes.push_back(wiimote);
    }
    out = std::move(wiimotes);
    return true;
}

bool read_game_dialog(const std::vector<uint8_t>& body, ExternalGameDialog& out) {
    BodyReader reader{body};
    const uint8_t kind = reader.u8();
    if (kind > static_cast<uint8_t>(ExternalGameDialogKind::Keyboard)) return false;
    ExternalGameDialog dialog;
    dialog.kind = static_cast<ExternalGameDialogKind>(kind);
    dialog.serial = reader.u32();
    dialog.title = reader.text();
    dialog.text = reader.text();
    if (dialog.title.size() > kMaxDialogText || dialog.text.size() > kMaxDialogText) return false;
    const uint8_t buttons = reader.u8();
    if (buttons > kMaxDialogButtons) return false;
    for (uint8_t index = 0; index < buttons && reader.ok; ++index) dialog.buttons.push_back(reader.text());
    dialog.max_length = reader.u32();
    if (!reader.ok) return false;
    out = std::move(dialog);
    return true;
}

}  // namespace

// --- consumer ---------------------------------------------------------------

ExternalFrameLink::~ExternalFrameLink() { close(); }

std::string ExternalFrameLink::default_socket_path() {
#if defined(_WIN32)
    // The user's own temporary folder, in UTF-8 with forward slashes.
    wchar_t folder[MAX_PATH + 1] = {};
    const DWORD length = ::GetTempPathW(MAX_PATH + 1, folder);
    std::string path;
    if (length > 0 && length <= MAX_PATH) {
        const int bytes = ::WideCharToMultiByte(CP_UTF8, 0, folder, static_cast<int>(length), nullptr, 0, nullptr,
                                                nullptr);
        path.resize(static_cast<std::size_t>(bytes > 0 ? bytes : 0));
        if (bytes > 0) {
            ::WideCharToMultiByte(CP_UTF8, 0, folder, static_cast<int>(length), path.data(), bytes, nullptr,
                                  nullptr);
        }
    }
    for (char& character : path) {
        if (character == '\\') character = '/';
    }
    if (path.empty()) path = "C:/Windows/Temp/";
    if (path.back() != '/') path += '/';
    return path + "dualscreen-external.link";
#else
    const char* runtime = std::getenv("XDG_RUNTIME_DIR");
    if (runtime != nullptr && runtime[0] != '\0') {
        return std::string(runtime) + "/dualscreen-external.sock";
    }
    return "/tmp/dualscreen-external-" + std::to_string(::getuid()) + ".sock";
#endif
}

bool ExternalFrameLink::listen(const std::string& socket_path, std::string* error) {
    close();
    socket_path_ = socket_path;

    // Room for the overlay after the frames: see ExternalOverlayArea. Never
    // touched by a producer that cannot draw one, so it costs nothing there.
    const std::size_t bytes = ExternalCameraArea::end();
#if defined(_WIN32)
    memory_name_ = new_memory_name();
    const unsigned long long size = bytes;
    memory_mapping_ = ::CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                           static_cast<DWORD>(size >> 32), static_cast<DWORD>(size & 0xFFFFFFFFu),
                                           memory_name_.c_str());
    if (memory_mapping_ == nullptr) {
        if (error != nullptr) *error = "no shared memory: " + link_error_text();
        close();
        return false;
    }
    memory_ = ::MapViewOfFile(memory_mapping_, FILE_MAP_ALL_ACCESS, 0, 0, bytes);
    if (memory_ == nullptr) {
        if (error != nullptr) *error = "could not map the shared memory: " + link_error_text();
        close();
        return false;
    }
#else
#if defined(__ANDROID__) && __ANDROID_API__ < 30
    // Bionic only wraps it from Android 11; the kernel has had it far longer.
    memory_fd_ = static_cast<int>(::syscall(__NR_memfd_create, "dualscreen-frames", MFD_CLOEXEC));
#else
    memory_fd_ = ::memfd_create("dualscreen-frames", MFD_CLOEXEC);
#endif
    if (memory_fd_ < 0) {
        if (error != nullptr) *error = std::string("no shared memory: ") + std::strerror(errno);
        return false;
    }
    if (::ftruncate(memory_fd_, static_cast<off_t>(bytes)) != 0) {
        if (error != nullptr) {
            *error = std::string("could not size the shared memory: ") + std::strerror(errno);
        }
        close();
        return false;
    }
    memory_ = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, memory_fd_, 0);
    if (memory_ == MAP_FAILED) {
        memory_ = nullptr;
        if (error != nullptr) {
            *error = std::string("could not map the shared memory: ") + std::strerror(errno);
        }
        close();
        return false;
    }
#endif
    // Placement-new rather than memset: the atomics in here have to be
    // constructed, and a zeroed buffer is only accidentally a valid one.
    new (memory_) ExternalSharedHeader();
    new (overlay_area()) ExternalOverlayArea();
    new (static_cast<uint8_t*>(memory_)+ExternalCameraArea::offset()) ExternalCameraArea();
    header()->magic.store(ExternalSharedHeader::kMagic, std::memory_order_relaxed);
    header()->version.store(ExternalSharedHeader::kVersion, std::memory_order_release);

    listen_fd_ = listen_at(socket_path_, error);
    if (listen_fd_ < 0) {
        close();
        return false;
    }
    return true;
}

void ExternalFrameLink::close() {
    camera_wanted_=false; camera_restart_=0; camera_next_slot_=0; camera_serial_=0; have_sent_camera_=false; sent_camera_connected_=false;
    microphone_wanted_=false;
    if (peer_fd_ >= 0) {
        link_close(peer_fd_);
        peer_fd_ = -1;
    }
    if (listen_fd_ >= 0) {
        link_close(listen_fd_);
        listen_fd_ = -1;
    }
#if defined(_WIN32)
    if (memory_ != nullptr) {
        ::UnmapViewOfFile(memory_);
        memory_ = nullptr;
    }
    if (memory_mapping_ != nullptr) {
        ::CloseHandle(memory_mapping_);
        memory_mapping_ = nullptr;
    }
    memory_name_.clear();
#else
    if (memory_ != nullptr) {
        ::munmap(memory_, ExternalCameraArea::end());
        memory_ = nullptr;
    }
    if (memory_fd_ >= 0) {
        ::close(memory_fd_);
        memory_fd_ = -1;
    }
#endif
    if (!socket_path_.empty()) {
        remove_link_path(socket_path_);
        socket_path_.clear();
    }
    have_info_ = false;
    info_ = ExternalStreamInfo();
    inbox_.clear();
    audio_[0].clear();
    audio_[1].clear();
    pending_[0] = Pending();
    pending_[1] = Pending();
    // A pad is only sent when it differs from the last one sent, so what was
    // sent to a game that has gone has to be forgotten with it -- otherwise the
    // next game's first pad is silently withheld for matching a session it was
    // never part of.
    sent_input_ = ExternalInput();
    have_sent_input_ = false;
    // Same reasoning for what screen and size were last asked for: a request
    // that only matched the producer that has gone would leave the next one
    // never told what to capture at all.
    sent_screen_.reset();
    sent_max_width_ = -1;
    sent_max_height_ = -1;
    rumble_active_ = false;
    have_new_rumble_ = false;
    // Every player, for the same reason as the GamePad's pad above.
    for (int player = 0; player < kExternalPlayers; ++player) {
        sent_player_input_[player] = ExternalInput();
        sent_player_connected_[player] = false;
        have_sent_player_[player] = false;
    }
    player_rumble_.clear();
    // An overlay is shown by one producer; the next starts with none.
    next_overlay_slot_ = 0;
    overlay_slot_ = -1;
    overlay_shown_ = false;
    overlay_unsent_ = false;
    menu_key_ = false;
    sent_pointer_shown_.reset();
    overlay_taps_.clear();
    overlay_pointers_.clear();
    sent_pause_.reset();
    pause_states_.clear();
    menu_keyboard_.clear();
    graphic_packs_.reset();
    options_.reset();
    amiibo_results_.clear();
    amiibo_reading_.reset(); amiibo_writes_.clear();
    sent_game_dialogs_wanted_.reset();
    game_dialog_.reset();
    // A producer's remotes are its own, and go with it.
    real_wiimotes_.clear();
    sent_real_wiimote_players_.reset();
}

bool ExternalFrameLink::accept_peer(std::string* error) {
    bool waiting = false;
    const int fd = accept_from(listen_fd_, waiting);
    if (fd < 0) {
        if (waiting) {
            return true;  // nobody yet, which is not a failure
        }
        if (error != nullptr) *error = "could not accept: " + link_error_text();
        return false;
    }
    peer_fd_ = fd;
    // A fresh producer has been told nothing yet, whatever the last one was
    // told -- see close() for why these are tracked at all.
    sent_screen_.reset();
    sent_max_width_ = -1;
    sent_max_height_ = -1;
    next_overlay_slot_ = 0;
    overlay_slot_ = -1;
    overlay_shown_ = false;
    overlay_unsent_ = false;
    menu_key_ = false;
    sent_pointer_shown_.reset();
    overlay_taps_.clear();
    overlay_pointers_.clear();
    sent_pause_.reset();
    pause_states_.clear();
    menu_keyboard_.clear();
    graphic_packs_.reset();
    options_.reset();
    amiibo_results_.clear();
    amiibo_reading_.reset(); amiibo_writes_.clear();
    sent_game_dialogs_wanted_.reset();
    game_dialog_.reset();
    real_wiimotes_.clear();
    sent_real_wiimote_players_.reset();
    // The memory goes over first, before anything is said about it, so a
    // producer never has to handle a frame announcement for memory it cannot
    // see yet.
#if defined(_WIN32)
    const bool handed_over = send_memory_name(peer_fd_, memory_name_, ExternalCameraArea::end());
#else
    const bool handed_over = send_fd(peer_fd_, memory_fd_);
#endif
    if (!handed_over) {
        if (error != nullptr) *error = "could not hand over the shared memory";
        link_close(peer_fd_);
        peer_fd_ = -1;
        return false;
    }
    return true;
}

bool ExternalFrameLink::poll(std::string* error) {
    if (listen_fd_ < 0) {
        if (error != nullptr) *error = "nothing is listening";
        return false;
    }
    if (peer_fd_ < 0) {
        return accept_peer(error);
    }
    if (!read_messages(error)) {
        return false;
    }
    send_overlay_state();
    return true;
}

bool ExternalFrameLink::read_messages(std::string* error) {
    bool closed = false;
    if (!drain_socket(peer_fd_, inbox_, closed)) {
        if (error != nullptr) *error = "the game's link failed: " + link_error_text();
        return false;
    }

    ExternalControl kind = ExternalControl::Hello;
    std::vector<uint8_t> body;
    while (take_message(inbox_, kind, body)) {
        if (!handle_message(kind, body, error)) {
            return false;
        }
    }
    if (closed) {
        // The ordinary way a session ends: the game was closed.
        if (error != nullptr) *error = "the game closed";
        return false;
    }
    return true;
}

bool ExternalFrameLink::handle_message(ExternalControl kind, const std::vector<uint8_t>& body,
                                       std::string* error) {
    switch (kind) {
        case ExternalControl::Hello: {
            if (body.size() < 24) {
                if (error != nullptr) *error = "the game introduced itself with nonsense";
                return false;
            }
            info_.top_width = static_cast<int>(read_u32(body.data()));
            info_.top_height = static_cast<int>(read_u32(body.data() + 4));
            info_.bottom_width = static_cast<int>(read_u32(body.data() + 8));
            info_.bottom_height = static_cast<int>(read_u32(body.data() + 12));
            info_.audio_sample_rate = static_cast<int>(read_u32(body.data() + 16));
            info_.frames_per_second = static_cast<double>(read_u32(body.data() + 20)) / 1000.0;
            // A trailing word a producer built before it does not send.
            info_.features = body.size() >= 28 ? read_u32(body.data() + 24) : 0u;
            const bool sane = info_.top_width > 0 && info_.top_height > 0 &&
                              info_.bottom_width > 0 && info_.bottom_height > 0 &&
                              info_.top_width <= ExternalSharedHeader::kMaxWidth &&
                              info_.top_height <= ExternalSharedHeader::kMaxHeight &&
                              info_.bottom_width <= ExternalSharedHeader::kMaxWidth &&
                              info_.bottom_height <= ExternalSharedHeader::kMaxHeight;
            if (!sane) {
                if (error != nullptr) {
                    *error = "the game offered screens this cannot carry: " +
                             std::to_string(info_.top_width) + "x" +
                             std::to_string(info_.top_height) + " and " +
                             std::to_string(info_.bottom_width) + "x" +
                             std::to_string(info_.bottom_height);
                }
                return false;
            }
            have_info_ = true;
            return true;
        }
        case ExternalControl::Frame: {
            if (body.size() < 13) {
                return true;  // nothing usable, and not worth ending a session over
            }
            const int screen_index = body[0] == 0 ? 0 : 1;
            const int slot = static_cast<int>(read_u32(body.data() + 1));
            if (slot < 0 || slot >= ExternalSharedHeader::kSlotsPerScreen) {
                return true;
            }
            const uint64_t serial = static_cast<uint64_t>(read_u32(body.data() + 5)) |
                                    (static_cast<uint64_t>(read_u32(body.data() + 9)) << 32);
            uint64_t captured_us = 0;
            if (body.size() >= 21) {
                captured_us = static_cast<uint64_t>(read_u32(body.data() + 13)) |
                              (static_cast<uint64_t>(read_u32(body.data() + 17)) << 32);
            }
            // Only the newest is kept: this is a live picture and an older
            // frame has nothing to offer once a newer one exists.
            FrameCounts& counts = counts_[screen_index];
            ++counts.announced;
            if (pending_[screen_index].slot >= 0) {
                ++counts.missed;  // the last one, never taken
            }
            const uint64_t now_us = external_frame_clock_us();
            if (captured_us != 0 && captured_us <= now_us) {
                ++counts.timed_announced;
                counts.announced_age_us += now_us - captured_us;
            }
            if (serial >= pending_[screen_index].serial) {
                pending_[screen_index].slot = slot;
                pending_[screen_index].serial = serial;
                pending_[screen_index].captured_us = captured_us;
            }
            return true;
        }
        case ExternalControl::Audio: {
            if (body.empty()) {
                return true;
            }
            const int index = body[0] == 0 ? 0 : 1;
            const std::size_t samples = (body.size() - 1) / sizeof(int16_t);
            const auto* data = reinterpret_cast<const int16_t*>(body.data() + 1);
            auto& audio = audio_[index];
            audio.insert(audio.end(), data, data + samples);
            // A consumer that stopped taking audio must not make this grow
            // without bound. A second of it is far more than any jitter.
            const std::size_t cap =
                static_cast<std::size_t>(std::max(8000, info_.audio_sample_rate)) * 2;
            if (audio.size() > cap) {
                audio.erase(audio.begin(), audio.end() - static_cast<std::ptrdiff_t>(cap));
            }
            return true;
        }
        case ExternalControl::Rumble: {
            if (body.empty()) {
                return true;
            }
            rumble_active_ = body[0] != 0u;
            have_new_rumble_ = true;
            return true;
        }
        case ExternalControl::PlayerRumble: {
            if (body.size() < 2 || body[0] >= kExternalPlayers) {
                return true;
            }
            player_rumble_.emplace_back(static_cast<int>(body[0]), body[1] != 0u);
            // Bounded, like audio: a caller that never takes these must not
            // make them grow for ever. The newest are the ones that matter.
            if (player_rumble_.size() > 64) {
                player_rumble_.erase(player_rumble_.begin(),
                                     player_rumble_.end() - 64);
            }
            return true;
        }
        case ExternalControl::MenuKey:
            menu_key_ = true;
            return true;
        case ExternalControl::OverlayTap: {
            if (body.size() < 8) return true;
            std::array<float, 4> tap{};
            for (int i = 0; i < 4; ++i) {
                const uint16_t value = static_cast<uint16_t>(body[i * 2] | (body[i * 2 + 1] << 8));
                tap[static_cast<std::size_t>(i)] = static_cast<float>(value) / 65535.0f;
            }
            overlay_taps_.push_back(tap);
            // Bounded: a caller that never takes these must not grow them.
            if (overlay_taps_.size() > 16) overlay_taps_.erase(overlay_taps_.begin());
            return true;
        }
        case ExternalControl::OverlayPointer: {
            if (body.size() < 7 || body[0] > static_cast<uint8_t>(ExternalOverlayPointerKind::Wheel)) return true;
            ExternalOverlayPointer pointer;
            pointer.kind = static_cast<ExternalOverlayPointerKind>(body[0]);
            pointer.x = static_cast<float>(static_cast<uint16_t>(body[1] | (body[2] << 8))) / 65535.0f;
            pointer.y = static_cast<float>(static_cast<uint16_t>(body[3] | (body[4] << 8))) / 65535.0f;
            pointer.wheel = static_cast<float>(static_cast<int16_t>(static_cast<uint16_t>(body[5] | (body[6] << 8)))) / 100.0f;
            overlay_pointers_.push_back(pointer);
            // Bounded: a caller that never takes these must not grow them.
            if (overlay_pointers_.size() > 256) overlay_pointers_.erase(overlay_pointers_.begin());
            return true;
        }
        case ExternalControl::PauseState:
            if (body.empty() || body[0] > static_cast<uint8_t>(ExternalPauseState::NotListening)) {
                return true;
            }
            pause_states_.push_back(static_cast<ExternalPauseState>(body[0]));
            // Bounded like the taps above.
            if (pause_states_.size() > 16) pause_states_.erase(pause_states_.begin());
            return true;
        case ExternalControl::MenuKeyboard:
            if (body.size() < 2 || body[0] >= static_cast<uint8_t>(ExternalMenuKey::Count)) {
                return true;
            }
            menu_keyboard_.emplace_back(static_cast<ExternalMenuKey>(body[0]), body[1] != 0u);
            // Bounded like the taps above.
            if (menu_keyboard_.size() > 64) menu_keyboard_.erase(menu_keyboard_.begin());
            return true;
        case ExternalControl::GraphicPacks: {
            // Only the newest list matters; one that does not read is dropped.
            std::vector<ExternalGraphicPack> packs;
            if (read_graphic_packs(body, packs)) graphic_packs_ = std::move(packs);
            return true;
        }
        case ExternalControl::Options: {
            std::vector<ExternalOption> options;
            if (read_options(body, options)) options_ = std::move(options);
            return true;
        }
        case ExternalControl::GameDialog: {
            ExternalGameDialog dialog;
            if (read_game_dialog(body, dialog)) game_dialog_ = std::move(dialog);
            return true;
        }
        case ExternalControl::AmiiboWrite: {
            BodyReader reader{body}; ExternalAmiiboWrite request; request.serial=reader.u32(); request.path=reader.text();
            if(amiibo_write_supported() && request.serial && !request.path.empty() && request.path.size()<=4096 && reader.has(1064) && body.size()-reader.at==1064) {
                request.before.assign(body.begin()+reader.at,body.begin()+reader.at+532);
                request.after.assign(body.begin()+reader.at+532,body.end());
                if(amiibo_writes_.size()<4) amiibo_writes_.push_back(std::move(request));
            }
            return true;
        }
        case ExternalControl::AmiiboScanned:
            if (body.empty() || body[0] > static_cast<uint8_t>(ExternalAmiiboResult::NotItsKind)) {
                return true;
            }
            amiibo_results_.push_back(static_cast<ExternalAmiiboResult>(body[0]));
            if (amiibo_results_.size() > 16) amiibo_results_.erase(amiibo_results_.begin());
            return true;
        case ExternalControl::AmiiboReading:
            if (body.empty() || body[0] > static_cast<uint8_t>(ExternalAmiiboReading::Amiibo)) return true;
            amiibo_reading_ = static_cast<ExternalAmiiboReading>(body[0]);
            return true;
        case ExternalControl::RealWiimotes:
            read_real_wiimotes(body, real_wiimotes_);
            return true;
        case ExternalControl::MicrophoneWanted:
            if(body.size()==1 && body[0]<=1) microphone_wanted_=body[0]!=0;
            return true;
        case ExternalControl::CameraWanted:
            if(body.size()==5 && body[0]<=1) { camera_wanted_=body[0]!=0; camera_restart_=read_u32(body.data()+1); }
            return true;
        case ExternalControl::Shutdown:
            if (error != nullptr) *error = "the game closed";
            return false;
        case ExternalControl::Reset:
        case ExternalControl::Microphone:
        case ExternalControl::Camera:
        case ExternalControl::Input:
        case ExternalControl::PlayerInput:
        case ExternalControl::RequestScreen:
        case ExternalControl::Overlay:
        case ExternalControl::Pointer:
        case ExternalControl::Pause:
        case ExternalControl::GraphicPacksWanted:
        case ExternalControl::GraphicPackChange:
        case ExternalControl::OptionsWanted:
        case ExternalControl::OptionChange:
        case ExternalControl::AmiiboWriteResult:
        case ExternalControl::ScanAmiibo:
        case ExternalControl::GameDialogsWanted:
        case ExternalControl::GameDialogAnswer:
        case ExternalControl::OverlayAnimation:
        case ExternalControl::RealWiimotePlayers:
            // Ours to send, not to receive.
            return true;
    }
    return true;
}

bool ExternalFrameLink::wait_for_message(int timeout_ms) const {
    const int fd = peer_fd_ >= 0 ? peer_fd_ : listen_fd_;
    if (fd < 0) {
        return false;
    }
    LinkPollFd waiting {};
    waiting.fd = fd;
    waiting.events = kLinkReadable;
    return link_poll(&waiting, 1, timeout_ms) > 0;
}

ExternalFrameLink::FrameCounts ExternalFrameLink::take_frame_counts(ScreenId screen) {
    const int index = ExternalSharedHeader::screen_index(screen);
    const FrameCounts counts = counts_[index];
    counts_[index] = FrameCounts();
    return counts;
}

bool ExternalFrameLink::take_frame(ScreenId screen, ExternalFrame& out) {
    out.pixels.clear();
    out.width = 0;
    out.height = 0;
    const int index = ExternalSharedHeader::screen_index(screen);
    if (memory_ == nullptr || pending_[index].slot < 0) {
        return false;
    }
    const int slot = pending_[index].slot;
    pending_[index].slot = -1;  // taken; nothing new until the next announcement
    const uint64_t captured_us = pending_[index].captured_us;
    const uint64_t now_us = external_frame_clock_us();
    if (captured_us != 0 && captured_us <= now_us) {
        FrameCounts& counts = counts_[index];
        const uint64_t age_us = now_us - captured_us;
        ++counts.timed_taken;
        counts.taken_age_us += age_us;
        counts.taken_age_max_us = std::max(counts.taken_age_max_us, age_us);
    }

    ExternalSlotState& state = header()->slots[index][slot];
    // Twice around at most. A producer overwriting the slot we want is a lost
    // frame rather than something to wait for: by the time it settles there is
    // a newer one anyway.
    for (int attempt = 0; attempt < 2; ++attempt) {
        const uint64_t before = state.sequence.load(std::memory_order_acquire);
        if ((before & 1u) != 0) {
            continue;  // being written right now
        }
        const int width = static_cast<int>(state.width.load(std::memory_order_relaxed));
        const int height = static_cast<int>(state.height.load(std::memory_order_relaxed));
        if (width <= 0 || height <= 0 || width > ExternalSharedHeader::kMaxWidth ||
            height > ExternalSharedHeader::kMaxHeight) {
            return false;
        }
        const auto* source = reinterpret_cast<const uint32_t*>(
            static_cast<uint8_t*>(memory_) + ExternalSharedHeader::slot_offset(index, slot));
        out.pixels.assign(source, source + static_cast<std::size_t>(width) * height);

        const uint64_t after = state.sequence.load(std::memory_order_acquire);
        if (before == after) {
            out.width = width;
            out.height = height;
            out.serial = state.serial.load(std::memory_order_relaxed);
            return true;
        }
    }
    out.pixels.clear();
    return false;
}

void ExternalFrameLink::take_audio(ScreenId screen, std::vector<int16_t>& out) {
    auto& audio = audio_[ExternalSharedHeader::screen_index(screen)];
    out.swap(audio);
    audio.clear();
}

bool ExternalFrameLink::take_rumble(bool& out_active) {
    if (!have_new_rumble_) {
        return false;
    }
    have_new_rumble_ = false;
    out_active = rumble_active_;
    return true;
}

bool ExternalFrameLink::take_player_rumble(int& out_player, bool& out_active) {
    if (player_rumble_.empty()) {
        return false;
    }
    out_player = player_rumble_.front().first;
    out_active = player_rumble_.front().second;
    player_rumble_.erase(player_rumble_.begin());
    return true;
}

bool ExternalFrameLink::send_control(ExternalControl kind, const std::vector<uint8_t>& body) {
    if (peer_fd_ < 0) {
        return false;
    }
    std::vector<uint8_t> message;
    frame_message(kind, body, message);
    return write_all(peer_fd_, message.data(), message.size());
}

// send_input()'s own twin of write_best_effort, for the same reason that one
// exists: this app's poll loop is the one thread that both calls this (every
// frame the pad has moved) and pumps the audio taken off this same link out
// to a speaker or onward to a companion (see ExternalScreenSource's audio
// callback). A pad update blocking on a full send buffer would stall that
// audio right along with it -- heard as a cutout timed to whenever a stick or
// button actually moved, which is exactly what a blocking write_all() here
// used to risk. Unlike Frame and Audio, a dropped pad update cannot just be
// left dropped: `out_sent` is what lets send_input() below tell a real
// delivery from a drop, so a drop is retried rather than mistaken for sent.
bool ExternalFrameLink::send_control_best_effort(ExternalControl kind,
                                                  const std::vector<uint8_t>& body,
                                                  bool& out_sent) {
    out_sent = false;
    if (peer_fd_ < 0) {
        return false;
    }
    std::vector<uint8_t> message;
    frame_message(kind, body, message);
    return write_best_effort(peer_fd_, message.data(), message.size(), &out_sent);
}

void ExternalFrameLink::send_microphone(bool connected, const int16_t* samples, std::size_t count) {
    if (!this->connected() || !(info_.features & kExternalFeatureMicrophone) ||
        count > 1600 || (count && !samples)) return;
    std::vector<uint8_t> body{static_cast<uint8_t>(connected)};
    if (connected) for (std::size_t i=0;i<count;++i) put_u16(body,static_cast<uint16_t>(samples[i]));
    bool sent=false;
    send_control_best_effort(ExternalControl::Microphone,body,sent);
}

bool ExternalFrameLink::send_camera(bool connected,const ExternalCameraFrame& frame) {
    if(!this->connected() || !(info_.features&kExternalFeatureCamera) || frame.bytes.size()>ExternalCameraArea::kMaxBytes) return false;
    if(!connected && have_sent_camera_ && !sent_camera_connected_) return true;
    unsigned slot=0; uint64_t serial=0;
    if(connected) {
        slot=camera_next_slot_++%ExternalCameraArea::kSlots; serial=++camera_serial_;
        auto* area=reinterpret_cast<ExternalCameraArea*>(static_cast<uint8_t*>(memory_)+ExternalCameraArea::offset());
        auto& state=area->slots[slot];
        state.sequence.fetch_add(1,std::memory_order_acq_rel);
        std::memcpy(static_cast<uint8_t*>(memory_)+ExternalCameraArea::slot_offset(slot),frame.bytes.data(),frame.bytes.size());
        state.frame.store(frame.sequence,std::memory_order_relaxed);
        state.size.store(static_cast<uint32_t>(frame.bytes.size()),std::memory_order_relaxed);
        state.keyframe.store(frame.keyframe?1u:0u,std::memory_order_relaxed);
        state.serial.store(serial,std::memory_order_relaxed);
        state.sequence.fetch_add(1,std::memory_order_release);
    }
    std::vector<uint8_t> body{static_cast<uint8_t>(connected),static_cast<uint8_t>(slot)};
    put_u32(body,static_cast<uint32_t>(serial)); put_u32(body,static_cast<uint32_t>(serial>>32));
    bool sent=false; send_control_best_effort(ExternalControl::Camera,body,sent);
    if(sent) { have_sent_camera_=true; sent_camera_connected_=connected; }
    return sent;
}
void ExternalFrameProducer::send_camera_wanted(bool wanted,uint32_t restart) {
    if(fd_<0 || (have_camera_wanted_ && wanted==sent_camera_wanted_ && restart==sent_camera_restart_)) return;
    std::vector<uint8_t> body{static_cast<uint8_t>(wanted)}; put_u32(body,restart);
    std::vector<uint8_t> message; frame_message(ExternalControl::CameraWanted,body,message);
    bool sent=false; write_best_effort(fd_,message.data(),message.size(),&sent);
    if(sent) { have_camera_wanted_=true; sent_camera_wanted_=wanted; sent_camera_restart_=restart; }
}
void ExternalFrameProducer::send_microphone_wanted(bool wanted) {
    if(fd_<0 || (have_microphone_wanted_ && wanted==sent_microphone_wanted_)) return;
    std::vector<uint8_t> body{static_cast<uint8_t>(wanted)};
    std::vector<uint8_t> message; frame_message(ExternalControl::MicrophoneWanted,body,message);
    bool sent=false; write_best_effort(fd_,message.data(),message.size(),&sent);
    if(sent) { have_microphone_wanted_=true; sent_microphone_wanted_=wanted; }
}

void ExternalFrameLink::request_reset() { send_control(ExternalControl::Reset, {}); }

bool ExternalFrameLink::publish_overlay(const uint8_t* rgba, int width, int height,
                                        bool takes_input) {
    if (!overlay_supported() || memory_ == nullptr || rgba == nullptr || width <= 0 ||
        height <= 0 || width > overlay_max_width() || height > overlay_max_height()) {
        return false;
    }
    // Never the slot last announced, which the producer may be copying now.
    const int slot = next_overlay_slot_;
    next_overlay_slot_ = (slot + 1) % ExternalOverlayArea::kSlots;

    ExternalSlotState& state = overlay_area()->slots[slot];
    const uint64_t sequence = state.sequence.load(std::memory_order_relaxed);
    state.sequence.store(sequence + 1, std::memory_order_release);
    std::memcpy(static_cast<uint8_t*>(memory_) + ExternalOverlayArea::slot_offset(slot, large_overlay()), rgba,
                static_cast<std::size_t>(width) * height * 4);
    ++overlay_serial_;
    state.width.store(static_cast<uint32_t>(width), std::memory_order_relaxed);
    state.height.store(static_cast<uint32_t>(height), std::memory_order_relaxed);
    state.serial.store(overlay_serial_, std::memory_order_relaxed);
    state.sequence.store(sequence + 2, std::memory_order_release);

    overlay_slot_ = slot;
    overlay_shown_ = true;
    overlay_takes_input_ = takes_input;
    overlay_unsent_ = true;
    send_overlay_state();
    return true;
}

bool ExternalFrameLink::publish_overlay_animation(ExternalOverlayAnimation::Mode mode, const uint8_t* backdrop,
                                                  const uint8_t* contents, int width, int height,
                                                  bool takes_input) {
    if (!overlay_animation_supported() || memory_ == nullptr || backdrop == nullptr || contents == nullptr ||
        width <= 0 || height <= 0 || width > overlay_max_width() || height > overlay_max_height()) {
        return false;
    }
    // Both slots: the producer copies them out as soon as it hears, and the
    // next ordinary picture after an animation is long after that.
    ++overlay_serial_;
    const uint8_t* pictures[2] = {backdrop, contents};
    for (int slot = 0; slot < 2; ++slot) {
        ExternalSlotState& state = overlay_area()->slots[slot];
        const uint64_t sequence = state.sequence.load(std::memory_order_relaxed);
        state.sequence.store(sequence + 1, std::memory_order_release);
        std::memcpy(static_cast<uint8_t*>(memory_) + ExternalOverlayArea::slot_offset(slot, large_overlay()),
                    pictures[slot],
                    static_cast<std::size_t>(width) * height * 4);
        state.width.store(static_cast<uint32_t>(width), std::memory_order_relaxed);
        state.height.store(static_cast<uint32_t>(height), std::memory_order_relaxed);
        state.serial.store(overlay_serial_, std::memory_order_relaxed);
        state.sequence.store(sequence + 2, std::memory_order_release);
    }
    next_overlay_slot_ = 0;
    overlay_slot_ = 1;
    overlay_shown_ = true;
    overlay_takes_input_ = takes_input;
    // Said here and not left for send_overlay_state(): the producer is up
    // from this message on, and an Overlay after it would show the menu
    // alone, without what is behind it.
    overlay_unsent_ = false;
    std::vector<uint8_t> body;
    body.push_back(static_cast<uint8_t>(mode));
    body.push_back(0u);
    body.push_back(1u);
    put_u32(body, static_cast<uint32_t>(overlay_serial_ & 0xFFFFFFFFu));
    put_u32(body, static_cast<uint32_t>((overlay_serial_ >> 32) & 0xFFFFFFFFu));
    body.push_back(takes_input ? 1u : 0u);
    return send_control(ExternalControl::OverlayAnimation, body);
}

void ExternalFrameLink::hide_overlay() {
    if (!overlay_shown_) {
        return;
    }
    overlay_shown_ = false;
    overlay_unsent_ = true;
    send_overlay_state();
}

// Never blocks, like send_input(), and for its reason; only the newest state
// matters, so one that could not go is simply tried again by the next poll().
void ExternalFrameLink::send_overlay_state() {
    if (!overlay_unsent_) {
        return;
    }
    if (!overlay_supported()) {
        overlay_unsent_ = false;
        return;
    }
    std::vector<uint8_t> body;
    body.push_back(!overlay_shown_ ? 0u : overlay_takes_input_ ? 1u : 2u);
    body.push_back(static_cast<uint8_t>(std::max(0, overlay_slot_)));
    put_u32(body, static_cast<uint32_t>(overlay_serial_ & 0xFFFFFFFFu));
    put_u32(body, static_cast<uint32_t>((overlay_serial_ >> 32) & 0xFFFFFFFFu));
    bool sent = false;
    send_control_best_effort(ExternalControl::Overlay, body, sent);
    if (sent) {
        overlay_unsent_ = false;
    }
}

void ExternalFrameLink::set_pointer_shown(bool shown) {
    if (sent_pointer_shown_ == shown) {
        return;
    }
    std::vector<uint8_t> body;
    body.push_back(shown ? 1u : 0u);
    bool sent = false;
    send_control_best_effort(ExternalControl::Pointer, body, sent);
    if (sent) {
        sent_pointer_shown_ = shown;
    }
}

bool ExternalFrameLink::take_overlay_pointer(ExternalOverlayPointer& out) {
    if (overlay_pointers_.empty()) return false;
    out = overlay_pointers_.front();
    overlay_pointers_.erase(overlay_pointers_.begin());
    return true;
}

bool ExternalFrameLink::take_overlay_tap(float& press_x, float& press_y, float& x, float& y) {
    if (overlay_taps_.empty()) {
        return false;
    }
    const std::array<float, 4> tap = overlay_taps_.front();
    overlay_taps_.erase(overlay_taps_.begin());
    press_x = tap[0];
    press_y = tap[1];
    x = tap[2];
    y = tap[3];
    return true;
}

bool ExternalFrameLink::take_menu_key() {
    const bool pressed = menu_key_;
    menu_key_ = false;
    return pressed;
}

void ExternalFrameLink::request_pause(bool pause) {
    if (!pause_supported() || sent_pause_ == pause) {
        return;
    }
    // Asked for once, when the menu opens or closes, so it waits for room
    // rather than being dropped, as a reset does.
    std::vector<uint8_t> body;
    body.push_back(pause ? 1u : 0u);
    if (send_control(ExternalControl::Pause, body)) {
        sent_pause_ = pause;
    }
}

bool ExternalFrameLink::take_pause_state(ExternalPauseState& out) {
    if (pause_states_.empty()) {
        return false;
    }
    out = pause_states_.front();
    pause_states_.erase(pause_states_.begin());
    return true;
}

bool ExternalFrameLink::take_menu_keyboard(ExternalMenuKey& key, bool& down) {
    if (menu_keyboard_.empty()) {
        return false;
    }
    key = menu_keyboard_.front().first;
    down = menu_keyboard_.front().second;
    menu_keyboard_.erase(menu_keyboard_.begin());
    return true;
}

// Both asked for by a press in the menu, so both wait for room, as a reset
// does, rather than being dropped.
void ExternalFrameLink::request_graphic_packs() {
    if (!graphic_packs_supported()) return;
    send_control(ExternalControl::GraphicPacksWanted, {});
}

bool ExternalFrameLink::take_graphic_packs(std::vector<ExternalGraphicPack>& out) {
    if (!graphic_packs_) return false;
    out = std::move(*graphic_packs_);
    graphic_packs_.reset();
    return true;
}

void ExternalFrameLink::request_options() {
    if (!options_supported()) return;
    send_control(ExternalControl::OptionsWanted, {});
}

bool ExternalFrameLink::take_options(std::vector<ExternalOption>& out) {
    if (!options_) return false;
    out = std::move(*options_);
    options_.reset();
    return true;
}

void ExternalFrameLink::change_option(const std::string& id, int choice) {
    if (!options_supported() || choice < 0) return;
    std::vector<uint8_t> body;
    put_text(body, id);
    put_u32(body, static_cast<uint32_t>(choice));
    send_control(ExternalControl::OptionChange, body);
}

void ExternalFrameLink::scan_amiibo(const std::string& path,bool physical) {
    if (!amiibo_supported()) return;
    std::vector<uint8_t> body;
    put_text(body, path);
    if(physical && amiibo_write_supported()) body.push_back(1);
    send_control(ExternalControl::ScanAmiibo, body);
}

bool ExternalFrameLink::take_amiibo_write(ExternalAmiiboWrite& write) {
    if(amiibo_writes_.empty()) return false;
    write=std::move(amiibo_writes_.front()); amiibo_writes_.erase(amiibo_writes_.begin()); return true;
}
void ExternalFrameLink::send_amiibo_write_result(uint32_t serial,bool success) {
    std::vector<uint8_t> body; put_u32(body,serial); body.push_back(success?1:0);
    send_control(ExternalControl::AmiiboWriteResult,body);
}

bool ExternalFrameLink::take_amiibo_result(ExternalAmiiboResult& out) {
    if (amiibo_results_.empty()) return false;
    out = amiibo_results_.front();
    amiibo_results_.erase(amiibo_results_.begin());
    return true;
}

void ExternalFrameLink::want_game_dialogs(bool wanted) {
    if (!game_dialogs_supported() || sent_game_dialogs_wanted_ == wanted) return;
    if (send_control(ExternalControl::GameDialogsWanted, {static_cast<uint8_t>(wanted ? 1u : 0u)})) {
        sent_game_dialogs_wanted_ = wanted;
    }
}

bool ExternalFrameLink::take_game_dialog(ExternalGameDialog& out) {
    if (!game_dialog_) return false;
    out = std::move(*game_dialog_);
    game_dialog_.reset();
    return true;
}

void ExternalFrameLink::answer_game_dialog(const ExternalGameDialogAnswer& answer) {
    if (!game_dialogs_supported()) return;
    std::vector<uint8_t> body;
    put_u32(body, answer.serial);
    body.push_back(static_cast<uint8_t>(std::clamp(answer.button, 0, 255)));
    put_text(body, answer.text);
    send_control(ExternalControl::GameDialogAnswer, body);
}

void ExternalFrameLink::change_graphic_pack(const ExternalGraphicPackChange& change) {
    if (!graphic_packs_supported()) return;
    std::vector<uint8_t> body;
    put_text(body, change.id);
    body.push_back(static_cast<uint8_t>(change.kind));
    body.push_back(change.enabled ? 1u : 0u);
    put_text(body, change.category);
    put_text(body, change.preset);
    send_control(ExternalControl::GraphicPackChange, body);
}

void ExternalFrameLink::send_input(const ExternalInput& input) {
    // Only when it changed. A pad that is not being touched is the common case
    // and it would otherwise cost a message every frame for nothing.
    if (have_sent_input_ && input == sent_input_) {
        return;
    }
    std::vector<uint8_t> body;
    body.reserve(kInputBytes);
    put_input(body, input);
    bool sent = false;
    send_control_best_effort(ExternalControl::Input, body, sent);
    // Only marked sent when it actually reached the wire -- a drop leaves
    // sent_input_ stale, so the unchanged `input` above still reads as
    // different next call and gets tried again rather than lost until the
    // pad happens to move again.
    if (sent) {
        sent_input_ = input;
        have_sent_input_ = true;
    }
}

void ExternalFrameLink::send_real_wiimote_players(const std::array<uint32_t, kExternalPlayers>& ids) {
    if (!real_wiimotes_supported() || sent_real_wiimote_players_ == ids) return;
    std::vector<uint8_t> body;
    for (const uint32_t id : ids) put_u32(body, id);
    if (send_control(ExternalControl::RealWiimotePlayers, body)) sent_real_wiimote_players_ = ids;
}

void ExternalFrameLink::send_player_input(int player, bool connected, const ExternalInput& input) {
    if (player < 0 || player >= kExternalPlayers) {
        return;
    }
    // A player nothing feeds has no pad worth describing; what matters is
    // only that it is gone, so its state is compared as empty.
    const ExternalInput& state = connected ? input : ExternalInput();
    if (have_sent_player_[player] && sent_player_connected_[player] == connected &&
        sent_player_input_[player] == state) {
        return;
    }
    std::vector<uint8_t> body;
    body.reserve(2 + kInputBytes);
    body.push_back(static_cast<uint8_t>(player));
    body.push_back(connected ? 1u : 0u);
    put_input(body, state);
    bool sent = false;
    send_control_best_effort(ExternalControl::PlayerInput, body, sent);
    // Recorded only once it is really on the wire -- see send_input().
    if (sent) {
        sent_player_input_[player] = state;
        sent_player_connected_[player] = connected;
        have_sent_player_[player] = true;
    }
}

void ExternalFrameLink::request_screen(std::optional<ScreenId> screen, int max_width,
                                       int max_height, std::optional<ScreenId> shown, uint8_t mirrored) {
    // Clamped rather than trusted: these come from a companion device's own
    // reported window size, and a negative or absurd one must not turn into a
    // capture size the producer then tries to allocate for.
    max_width = std::max(0, std::min(max_width, ExternalSharedHeader::kMaxWidth));
    max_height = std::max(0, std::min(max_height, ExternalSharedHeader::kMaxHeight));
    if (screen == sent_screen_ && max_width == sent_max_width_ &&
        max_height == sent_max_height_ && have_sent_shown_ && shown == sent_shown_ && mirrored == sent_mirrored_) {
        return;  // Nothing has changed; see sent_screen_.
    }
    std::vector<uint8_t> body;
    // 0/1 for a screen, 2 for none -- ScreenId has no "none" of its own (see
    // screen_id.hpp), so that has to be spelled out here rather than cast.
    if (!screen.has_value()) {
        body.push_back(2u);
    } else {
        body.push_back(*screen == ScreenId::Top ? 0u : 1u);
    }
    // Appended after the byte that used to be the whole message, so a
    // producer built before this existed reads the screen and ignores the
    // rest rather than failing to parse it at all.
    const uint16_t width = static_cast<uint16_t>(max_width);
    const uint16_t height = static_cast<uint16_t>(max_height);
    body.push_back(static_cast<uint8_t>(width & 0xFFu));
    body.push_back(static_cast<uint8_t>((width >> 8) & 0xFFu));
    body.push_back(static_cast<uint8_t>(height & 0xFFu));
    body.push_back(static_cast<uint8_t>((height >> 8) & 0xFFu));
    // Appended in its turn, the same way and for the same reason: a producer
    // built before this existed stops reading after the size and falls back
    // to choosing its own screen, which is what it did anyway.
    body.push_back(!shown.has_value() ? 2u : (*shown == ScreenId::Top ? 0u : 1u));
    // And the screens to send as well as show, the same way again.
    body.push_back(static_cast<uint8_t>(mirrored & 3u));
    if (!send_control(ExternalControl::RequestScreen, body)) {
        return;  // Not recorded as sent, so the next call tries again.
    }
    sent_screen_ = screen;
    sent_max_width_ = max_width;
    sent_max_height_ = max_height;
    sent_shown_ = shown;
    sent_mirrored_ = static_cast<uint8_t>(mirrored & 3u);
    have_sent_shown_ = true;
}

// --- producer ---------------------------------------------------------------

ExternalFrameProducer::~ExternalFrameProducer() { close(); }

bool ExternalFrameProducer::connect(const std::string& socket_path,
                                    const ExternalStreamInfo& info, std::string* error) {
    close();
    fd_ = connect_to(socket_path, error);
    if (fd_ < 0) {
        close();
        return false;
    }
#if defined(_WIN32)
    std::string name;
    std::size_t offered = 0;
    if (!receive_memory_name(fd_, name, offered)) {
        if (error != nullptr) *error = "the far end did not hand over any shared memory";
        close();
        return false;
    }
    memory_mapping_ = ::OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, name.c_str());
    if (memory_mapping_ == nullptr || offered < ExternalSharedHeader::total_bytes()) {
        if (error != nullptr) *error = "could not open the shared memory: " + link_error_text();
        close();
        return false;
    }
    memory_bytes_ = offered >= ExternalCameraArea::end() ? ExternalCameraArea::end()
                    : offered >= ExternalOverlayArea::large_end() ? ExternalOverlayArea::large_end()
                    : offered >= ExternalOverlayArea::end()     ? ExternalOverlayArea::end()
                                                                : ExternalSharedHeader::total_bytes();
    memory_ = ::MapViewOfFile(memory_mapping_, FILE_MAP_ALL_ACCESS, 0, 0, memory_bytes_);
    if (memory_ == nullptr) {
        if (error != nullptr) *error = "could not map the shared memory: " + link_error_text();
        close();
        return false;
    }
#else
    if (!receive_fd(fd_, memory_fd_)) {
        if (error != nullptr) *error = "the far end did not hand over any shared memory";
        close();
        return false;
    }
    // The overlay too when the consumer made room for it -- an older one's
    // memory ends with the frames, and is mapped exactly as it always was.
    struct stat described {};
    const std::size_t size = ::fstat(memory_fd_, &described) == 0 && described.st_size > 0
                                 ? static_cast<std::size_t>(described.st_size)
                                 : 0;
    memory_bytes_ = size >= ExternalCameraArea::end() ? ExternalCameraArea::end()
                    : size >= ExternalOverlayArea::large_end() ? ExternalOverlayArea::large_end()
                    : size >= ExternalOverlayArea::end()     ? ExternalOverlayArea::end()
                                                             : ExternalSharedHeader::total_bytes();
    memory_ = ::mmap(nullptr, memory_bytes_, PROT_READ | PROT_WRITE, MAP_SHARED, memory_fd_, 0);
    if (memory_ == MAP_FAILED) {
        memory_ = nullptr;
        if (error != nullptr) {
            *error = std::string("could not map the shared memory: ") + std::strerror(errno);
        }
        close();
        return false;
    }
#endif
    if (header()->magic.load(std::memory_order_acquire) != ExternalSharedHeader::kMagic ||
        header()->version.load(std::memory_order_acquire) != ExternalSharedHeader::kVersion) {
        if (error != nullptr) *error = "the far end is speaking a different version of this";
        close();
        return false;
    }

    std::vector<uint8_t> body;
    put_u32(body, static_cast<uint32_t>(info.top_width));
    put_u32(body, static_cast<uint32_t>(info.top_height));
    put_u32(body, static_cast<uint32_t>(info.bottom_width));
    put_u32(body, static_cast<uint32_t>(info.bottom_height));
    put_u32(body, static_cast<uint32_t>(info.audio_sample_rate));
    put_u32(body, static_cast<uint32_t>(info.frames_per_second * 1000.0 + 0.5));
    // An overlay is only offered when there is memory to carry it.
    uint32_t features = overlay_available() ? info.features : (info.features & ~kExternalFeatureOverlay);
    if (!large_overlay_available()) features &= ~kExternalFeatureLargeOverlay;
    if (memory_bytes_<ExternalCameraArea::end()) features &= ~kExternalFeatureCamera;
    large_overlay_ = (features & kExternalFeatureLargeOverlay) != 0u;
    put_u32(body, features);
    std::vector<uint8_t> message;
    frame_message(ExternalControl::Hello, body, message);
    if (!write_all(fd_, message.data(), message.size())) {
        if (error != nullptr) *error = "could not introduce itself";
        close();
        return false;
    }
    // Non-blocking only after the handshake, which is the one part that has to
    // happen in order.
    link_non_blocking(fd_);
    return true;
}

void ExternalFrameProducer::close() {
    camera_connected_=camera_have_sequence_=camera_need_restart_=have_camera_wanted_=have_microphone_wanted_=false;
    camera_waiting_key_=true; camera_frames_.clear();
    microphone_connected_=false; microphone_.clear();
    if (fd_ >= 0) {
        link_close(fd_);
        fd_ = -1;
    }
#if defined(_WIN32)
    if (memory_ != nullptr) {
        ::UnmapViewOfFile(memory_);
        memory_ = nullptr;
    }
    if (memory_mapping_ != nullptr) {
        ::CloseHandle(memory_mapping_);
        memory_mapping_ = nullptr;
    }
#else
    if (memory_ != nullptr) {
        ::munmap(memory_, memory_bytes_);
        memory_ = nullptr;
    }
    if (memory_fd_ >= 0) {
        ::close(memory_fd_);
        memory_fd_ = -1;
    }
#endif
    memory_bytes_ = 0;
    large_overlay_ = false;
    next_slot_[0] = 0;
    next_slot_[1] = 0;
    overlay_visible_ = false;
    overlay_slot_ = -1;
    overlay_serial_ = 0;
    overlay_taken_serial_ = 0;
    pointer_shown_ = true;
    pause_requests_.clear();
    graphic_packs_wanted_ = false;
    graphic_pack_changes_.clear();
    options_wanted_ = false;
    option_changes_.clear();
    amiibo_scans_.clear(); amiibo_write_results_.clear();
    sent_amiibo_reading_.reset();
    game_dialogs_wanted_ = false;
    game_dialog_answers_.clear();
    sent_real_wiimotes_.reset();
    real_wiimote_players_ = {};
    inbox_.clear();
    // Same reason as the other end: whether a pad has ever arrived is a fact
    // about one session, and a fork reads it to decide whether to keep using
    // its own controllers.
    input_ = ExternalInput();
    have_input_ = false;
    // Same reasoning again: a motor that was on for a session now over is not
    // a fact about the next one, and a fresh connection must be free to say
    // "on" again from nothing rather than have that be a no-op because this
    // remembered it from before.
    sent_rumble_ = false;
    have_sent_rumble_ = false;
    // And every player, on both counts.
    for (int player = 0; player < kExternalPlayers; ++player) {
        player_input_[player] = ExternalInput();
        player_connected_[player] = false;
        sent_player_rumble_[player] = false;
        have_sent_player_rumble_[player] = false;
    }
}

bool ExternalFrameProducer::publish(ScreenId screen, uint64_t serial, const uint32_t* pixels,
                                    int width, int height, int stride_pixels,
                                    std::string* error, uint64_t captured_us) {
    if (fd_ < 0 || memory_ == nullptr || pixels == nullptr) {
        if (error != nullptr) *error = "not connected";
        return false;
    }
    if (width <= 0 || height <= 0 || width > ExternalSharedHeader::kMaxWidth ||
        height > ExternalSharedHeader::kMaxHeight) {
        if (error != nullptr) {
            *error = "a screen this size cannot be carried: " + std::to_string(width) + "x" +
                     std::to_string(height);
        }
        return false;
    }
    const int index = ExternalSharedHeader::screen_index(screen);
    const int slot = next_slot_[index];
    next_slot_[index] = (slot + 1) % ExternalSharedHeader::kSlotsPerScreen;

    ExternalSlotState& state = header()->slots[index][slot];
    // Odd while writing, even when settled. A reader that sees either an odd
    // number or a different one afterwards knows it caught this mid-write.
    const uint64_t sequence = state.sequence.load(std::memory_order_relaxed);
    state.sequence.store(sequence + 1, std::memory_order_release);

    auto* destination = reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(memory_) +
                                                    ExternalSharedHeader::slot_offset(index, slot));
    if (stride_pixels == width) {
        std::memcpy(destination, pixels, static_cast<std::size_t>(width) * height * sizeof(uint32_t));
    } else {
        for (int row = 0; row < height; ++row) {
            std::memcpy(destination + static_cast<std::size_t>(row) * width,
                        pixels + static_cast<std::size_t>(row) * stride_pixels,
                        static_cast<std::size_t>(width) * sizeof(uint32_t));
        }
    }
    state.width.store(static_cast<uint32_t>(width), std::memory_order_relaxed);
    state.height.store(static_cast<uint32_t>(height), std::memory_order_relaxed);
    state.serial.store(serial, std::memory_order_relaxed);
    state.sequence.store(sequence + 2, std::memory_order_release);

    std::vector<uint8_t> body;
    body.push_back(static_cast<uint8_t>(index));
    put_u32(body, static_cast<uint32_t>(slot));
    put_u32(body, static_cast<uint32_t>(serial & 0xFFFFFFFFu));
    put_u32(body, static_cast<uint32_t>((serial >> 32) & 0xFFFFFFFFu));
    if (captured_us == 0) {
        captured_us = external_frame_clock_us();
    }
    put_u32(body, static_cast<uint32_t>(captured_us & 0xFFFFFFFFu));
    put_u32(body, static_cast<uint32_t>((captured_us >> 32) & 0xFFFFFFFFu));
    std::vector<uint8_t> message;
    frame_message(ExternalControl::Frame, body, message);
    if (!write_best_effort(fd_, message.data(), message.size())) {
        if (error != nullptr) *error = "the far end has gone";
        return false;
    }
    return true;
}

bool ExternalFrameProducer::send_audio(ScreenId screen, const int16_t* interleaved_stereo,
                                       std::size_t frames, std::string* error) {
    if (fd_ < 0 || interleaved_stereo == nullptr || frames == 0) {
        return true;
    }
    std::vector<uint8_t> body;
    body.push_back(static_cast<uint8_t>(ExternalSharedHeader::screen_index(screen)));
    const auto* bytes = reinterpret_cast<const uint8_t*>(interleaved_stereo);
    body.insert(body.end(), bytes, bytes + frames * 2 * sizeof(int16_t));
    std::vector<uint8_t> message;
    frame_message(ExternalControl::Audio, body, message);
    if (!write_best_effort(fd_, message.data(), message.size())) {
        if (error != nullptr) *error = "the far end has gone";
        return false;
    }
    return true;
}

void ExternalFrameProducer::send_rumble(bool active) {
    if (fd_ < 0) {
        return;
    }
    if (have_sent_rumble_ && active == sent_rumble_) {
        return;
    }
    std::vector<uint8_t> body;
    body.push_back(active ? 1u : 0u);
    std::vector<uint8_t> message;
    frame_message(ExternalControl::Rumble, body, message);
    // Recorded as sent only if it actually reached the wire. The check at the
    // top of this function is what makes that matter: this is diffed against
    // what was last delivered, so recording a value that was dropped means
    // every later call with that same value returns early and the edge never
    // arrives at all -- the motor stays stuck on whatever it was, for the rest
    // of the session. Leaving the recorded state alone instead means the next
    // call with the same value simply tries again.
    bool sent = false;
    write_best_effort(fd_, message.data(), message.size(), &sent);
    if (!sent) {
        return;
    }
    sent_rumble_ = active;
    have_sent_rumble_ = true;
}

void ExternalFrameProducer::send_player_rumble(int player, bool active) {
    if (fd_ < 0 || player < 0 || player >= kExternalPlayers) {
        return;
    }
    if (have_sent_player_rumble_[player] && active == sent_player_rumble_[player]) {
        return;
    }
    std::vector<uint8_t> body;
    body.push_back(static_cast<uint8_t>(player));
    body.push_back(active ? 1u : 0u);
    std::vector<uint8_t> message;
    frame_message(ExternalControl::PlayerRumble, body, message);
    // Recorded only once it is on the wire, for the reason send_rumble()
    // gives: a dropped edge recorded as sent would never be sent again.
    bool sent = false;
    write_best_effort(fd_, message.data(), message.size(), &sent);
    if (!sent) {
        return;
    }
    sent_player_rumble_[player] = active;
    have_sent_player_rumble_[player] = true;
}

void ExternalFrameProducer::send_menu_key() {
    if (fd_ < 0) {
        return;
    }
    // A key the player pressed once, so it waits for room rather than being
    // dropped -- briefly, and only ever on a keypress.
    std::vector<uint8_t> message;
    frame_message(ExternalControl::MenuKey, {}, message);
    write_all(fd_, message.data(), message.size());
}

void ExternalFrameProducer::send_overlay_tap(float press_x, float press_y, float x, float y) {
    if (fd_ < 0) {
        return;
    }
    std::vector<uint8_t> body;
    for (const float value : {press_x, press_y, x, y}) {
        const auto scaled = static_cast<uint16_t>(std::clamp(value, 0.0f, 1.0f) * 65535.0f + 0.5f);
        body.push_back(static_cast<uint8_t>(scaled & 0xFFu));
        body.push_back(static_cast<uint8_t>(scaled >> 8));
    }
    // A press the player made once, so it waits for room, as the menu key does.
    std::vector<uint8_t> message;
    frame_message(ExternalControl::OverlayTap, body, message);
    write_all(fd_, message.data(), message.size());
}

void ExternalFrameProducer::send_overlay_pointer(ExternalOverlayPointerKind kind, float x, float y,
                                                 float wheel) {
    if (fd_ < 0) {
        return;
    }
    std::vector<uint8_t> body;
    body.push_back(static_cast<uint8_t>(kind));
    for (const float value : {x, y}) {
        const auto scaled = static_cast<uint16_t>(std::clamp(value, 0.0f, 1.0f) * 65535.0f + 0.5f);
        body.push_back(static_cast<uint8_t>(scaled & 0xFFu));
        body.push_back(static_cast<uint8_t>(scaled >> 8));
    }
    const auto turned = static_cast<int16_t>(std::clamp(wheel * 100.0f, -32767.0f, 32767.0f));
    body.push_back(static_cast<uint8_t>(static_cast<uint16_t>(turned) & 0xFFu));
    body.push_back(static_cast<uint8_t>(static_cast<uint16_t>(turned) >> 8));
    // What the player's hand did, so it waits for room, as a tap does.
    std::vector<uint8_t> message;
    frame_message(ExternalControl::OverlayPointer, body, message);
    write_all(fd_, message.data(), message.size());
}

bool ExternalFrameProducer::take_pause_request(bool& out_pause) {
    if (pause_requests_.empty()) {
        return false;
    }
    out_pause = pause_requests_.front();
    pause_requests_.erase(pause_requests_.begin());
    return true;
}

void ExternalFrameProducer::send_pause_state(ExternalPauseState state) {
    if (fd_ < 0) {
        return;
    }
    // Said once per change, and the consumer waits on it, so it waits for
    // room as the menu key does.
    std::vector<uint8_t> message;
    frame_message(ExternalControl::PauseState, {static_cast<uint8_t>(state)}, message);
    write_all(fd_, message.data(), message.size());
}

bool ExternalFrameProducer::take_graphic_packs_wanted() {
    const bool wanted = graphic_packs_wanted_;
    graphic_packs_wanted_ = false;
    return wanted;
}

bool ExternalFrameProducer::take_graphic_pack_change(ExternalGraphicPackChange& out) {
    if (graphic_pack_changes_.empty()) return false;
    out = std::move(graphic_pack_changes_.front());
    graphic_pack_changes_.erase(graphic_pack_changes_.begin());
    return true;
}

void ExternalFrameProducer::send_graphic_packs(const std::vector<ExternalGraphicPack>& packs) {
    if (fd_ < 0) {
        return;
    }
    // An answer the menu is waiting on, so it waits for room.
    std::vector<uint8_t> body;
    put_graphic_packs(body, packs);
    std::vector<uint8_t> message;
    frame_message(ExternalControl::GraphicPacks, body, message);
    write_all(fd_, message.data(), message.size());
}

bool ExternalFrameProducer::take_options_wanted() {
    const bool wanted = options_wanted_;
    options_wanted_ = false;
    return wanted;
}

bool ExternalFrameProducer::take_option_change(std::string& id, int& choice) {
    if (option_changes_.empty()) return false;
    id = std::move(option_changes_.front().first);
    choice = option_changes_.front().second;
    option_changes_.erase(option_changes_.begin());
    return true;
}

void ExternalFrameProducer::send_options(const std::vector<ExternalOption>& options) {
    if (fd_ < 0) return;
    // An answer the menu is waiting on, so it waits for room.
    std::vector<uint8_t> body;
    put_options(body, options);
    std::vector<uint8_t> message;
    frame_message(ExternalControl::Options, body, message);
    write_all(fd_, message.data(), message.size());
}

bool ExternalFrameProducer::take_amiibo_scan(std::string& path,bool* physical) {
    if (amiibo_scans_.empty()) return false;
    path = std::move(amiibo_scans_.front().first);
    if(physical) *physical=amiibo_scans_.front().second;
    amiibo_scans_.erase(amiibo_scans_.begin());
    return true;
}

bool ExternalFrameProducer::send_amiibo_write(const ExternalAmiiboWrite& write) {
    if(fd_<0 || !write.serial || write.before.size()!=532 || write.after.size()!=532 || write.path.empty() || write.path.size()>4096) return false;
    std::vector<uint8_t> body; put_u32(body,write.serial); put_text(body,write.path);
    body.insert(body.end(),write.before.begin(),write.before.end()); body.insert(body.end(),write.after.begin(),write.after.end());
    std::vector<uint8_t> message; frame_message(ExternalControl::AmiiboWrite,body,message);
    return write_all(fd_,message.data(),message.size());
}
bool ExternalFrameProducer::take_amiibo_write_result(uint32_t serial,bool& success) {
    auto at=std::find_if(amiibo_write_results_.begin(),amiibo_write_results_.end(),[&](const auto& r){return r.first==serial;});
    if(at==amiibo_write_results_.end()) return false;
    success=at->second; amiibo_write_results_.erase(at); return true;
}

void ExternalFrameProducer::send_amiibo_result(ExternalAmiiboResult result) {
    if (fd_ < 0) return;
    std::vector<uint8_t> message;
    frame_message(ExternalControl::AmiiboScanned, {static_cast<uint8_t>(result)}, message);
    write_all(fd_, message.data(), message.size());
}

void ExternalFrameProducer::send_amiibo_reading(ExternalAmiiboReading reading) {
    if (fd_ < 0 || sent_amiibo_reading_ == reading) return;
    std::vector<uint8_t> message;
    frame_message(ExternalControl::AmiiboReading, {static_cast<uint8_t>(reading)}, message);
    if (write_all(fd_, message.data(), message.size())) sent_amiibo_reading_ = reading;
}

void ExternalFrameProducer::send_real_wiimotes(const std::vector<ExternalRealWiimote>& wiimotes) {
    if (fd_ < 0 || sent_real_wiimotes_ == wiimotes) return;
    std::vector<uint8_t> body;
    put_real_wiimotes(body, wiimotes);
    std::vector<uint8_t> message;
    frame_message(ExternalControl::RealWiimotes, body, message);
    if (write_all(fd_, message.data(), message.size())) sent_real_wiimotes_ = wiimotes;
}

void ExternalFrameProducer::send_game_dialog(const ExternalGameDialog& dialog) {
    if (fd_ < 0) return;
    std::vector<uint8_t> body;
    put_game_dialog(body, dialog);
    std::vector<uint8_t> message;
    frame_message(ExternalControl::GameDialog, body, message);
    write_all(fd_, message.data(), message.size());
}

bool ExternalFrameProducer::take_game_dialog_answer(ExternalGameDialogAnswer& out) {
    if (game_dialog_answers_.empty()) return false;
    out = std::move(game_dialog_answers_.front());
    game_dialog_answers_.erase(game_dialog_answers_.begin());
    return true;
}

void ExternalFrameProducer::send_menu_keyboard(ExternalMenuKey key, bool down) {
    if (fd_ < 0) {
        return;
    }
    // A key the player pressed, so it waits for room, as the menu key does.
    std::vector<uint8_t> message;
    frame_message(ExternalControl::MenuKeyboard,
                  {static_cast<uint8_t>(key), static_cast<uint8_t>(down ? 1u : 0u)}, message);
    write_all(fd_, message.data(), message.size());
}

bool ExternalFrameProducer::take_overlay(std::vector<uint8_t>& rgba, int& width, int& height) {
    if (memory_ == nullptr || !overlay_available() || !overlay_visible_ || overlay_slot_ < 0 ||
        overlay_serial_ == overlay_taken_serial_) {
        return false;
    }
    const auto* area = reinterpret_cast<const ExternalOverlayArea*>(
        static_cast<const uint8_t*>(memory_) + ExternalOverlayArea::offset());
    const ExternalSlotState& state = area->slots[overlay_slot_];
    const uint64_t before = state.sequence.load(std::memory_order_acquire);
    if ((before & 1u) != 0) {
        return false;  // being written: a newer announcement is on its way
    }
    const int w = static_cast<int>(state.width.load(std::memory_order_relaxed));
    const int h = static_cast<int>(state.height.load(std::memory_order_relaxed));
    if (w <= 0 || h <= 0 || w > ExternalOverlayArea::max_width(large_overlay_) ||
        h > ExternalOverlayArea::max_height(large_overlay_)) {
        return false;
    }
    const uint8_t* source =
        static_cast<const uint8_t*>(memory_) + ExternalOverlayArea::slot_offset(overlay_slot_, large_overlay_);
    rgba.assign(source, source + static_cast<std::size_t>(w) * h * 4);
    if (state.sequence.load(std::memory_order_acquire) != before) {
        return false;
    }
    overlay_taken_serial_ = overlay_serial_;
    width = w;
    height = h;
    return true;
}

bool ExternalFrameProducer::take_overlay_animation(ExternalOverlayAnimationFrames& out) {
    if (memory_ == nullptr || !overlay_available() || !animation_pending_) return false;
    const auto* area = reinterpret_cast<const ExternalOverlayArea*>(
        static_cast<const uint8_t*>(memory_) + ExternalOverlayArea::offset());
    const int slots[2] = {animation_backdrop_slot_, animation_contents_slot_};
    std::vector<uint8_t>* into[2] = {&out.backdrop, &out.contents};
    int width = 0;
    int height = 0;
    for (int index = 0; index < 2; ++index) {
        const ExternalSlotState& state = area->slots[slots[index]];
        const uint64_t before = state.sequence.load(std::memory_order_acquire);
        if ((before & 1u) != 0 || state.serial.load(std::memory_order_relaxed) != animation_serial_) {
            // Being written, or already written over: a newer word is coming.
            animation_pending_ = false;
            return false;
        }
        const int w = static_cast<int>(state.width.load(std::memory_order_relaxed));
        const int h = static_cast<int>(state.height.load(std::memory_order_relaxed));
        if (w <= 0 || h <= 0 || w > ExternalOverlayArea::max_width(large_overlay_) ||
            h > ExternalOverlayArea::max_height(large_overlay_) ||
            (index == 1 && (w != width || h != height))) {
            animation_pending_ = false;
            return false;
        }
        width = w;
        height = h;
        const uint8_t* source =
            static_cast<const uint8_t*>(memory_) + ExternalOverlayArea::slot_offset(slots[index], large_overlay_);
        into[index]->assign(source, source + static_cast<std::size_t>(w) * h * 4);
        if (state.sequence.load(std::memory_order_acquire) != before) {
            animation_pending_ = false;
            return false;
        }
    }
    animation_pending_ = false;
    out.mode = animation_mode_;
    out.takes_input = animation_takes_input_;
    out.width = width;
    out.height = height;
    return true;
}

bool ExternalFrameProducer::poll(bool& out_reset_requested, std::string* error) {
    out_reset_requested = false;
    if (fd_ < 0) {
        if (error != nullptr) *error = "not connected";
        return false;
    }
    bool closed = false;
    if (!drain_socket(fd_, inbox_, closed)) {
        if (error != nullptr) *error = link_error_text();
        return false;
    }
    ExternalControl kind = ExternalControl::Hello;
    std::vector<uint8_t> body;
    while (take_message(inbox_, kind, body)) {
        if (kind == ExternalControl::Reset) {
            out_reset_requested = true;
        } else if (kind == ExternalControl::Camera) {
            if(body.size()==10 && body[0]<=1 && body[1]<ExternalCameraArea::kSlots && memory_bytes_>=ExternalCameraArea::end()) {
                camera_connected_=body[0]!=0;
                if(!camera_connected_) {
                    camera_frames_.clear(); camera_have_sequence_=false; camera_waiting_key_=true; camera_need_restart_=false;
                } else {
                    const auto* area=reinterpret_cast<const ExternalCameraArea*>(static_cast<const uint8_t*>(memory_)+ExternalCameraArea::offset());
                    const auto& state=area->slots[body[1]];
                    const uint64_t before=state.sequence.load(std::memory_order_acquire);
                    const uint64_t serial=read_u32(body.data()+2)|(static_cast<uint64_t>(read_u32(body.data()+6))<<32);
                    const uint32_t size=state.size.load(std::memory_order_relaxed);
                    ExternalCameraFrame frame;
                    frame.sequence=state.frame.load(std::memory_order_relaxed);
                    frame.keyframe=state.keyframe.load(std::memory_order_relaxed)!=0;
                    bool valid=!(before&1u) && state.serial.load(std::memory_order_relaxed)==serial && size>0 && size<=ExternalCameraArea::kMaxBytes;
                    if(valid) {
                        const uint8_t* bytes=static_cast<const uint8_t*>(memory_)+ExternalCameraArea::slot_offset(body[1]);
                        frame.bytes.assign(bytes,bytes+size);
                        valid=state.sequence.load(std::memory_order_acquire)==before && state.serial.load(std::memory_order_relaxed)==serial;
                    }
                    if(!valid || (camera_have_sequence_ && frame.sequence!=camera_sequence_+1 && !frame.keyframe) || camera_frames_.size()>=8) {
                        camera_frames_.clear(); camera_waiting_key_=true; camera_need_restart_=true;
                    }
                    if(valid) {
                        camera_sequence_=frame.sequence; camera_have_sequence_=true;
                        if(frame.keyframe) { camera_waiting_key_=false; camera_need_restart_=false; }
                        if(!camera_waiting_key_) camera_frames_.push_back(std::move(frame));
                        else camera_need_restart_=true;
                    }
                }
            }
        } else if (kind == ExternalControl::Microphone) {
            if (!body.empty() && body[0]<=1 && body.size()<=3201 && body.size()%2==1 &&
                (body[0] || body.size()==1)) {
                microphone_connected_=body[0]!=0;
                if (!microphone_connected_) microphone_.clear();
                for(std::size_t i=1;i<body.size();i+=2) microphone_.push_back(static_cast<int16_t>(read_u16(body.data()+i)));
                if(microphone_.size()>3200) microphone_.erase(microphone_.begin(),microphone_.end()-3200);
            }
        } else if (kind == ExternalControl::Input) {
            if (body.size() >= kInputBytes) {
                input_ = read_input(body.data());
                have_input_ = true;
            }
        } else if (kind == ExternalControl::RealWiimotePlayers) {
            if (body.size() >= 4u * kExternalPlayers) {
                for (int player = 0; player < kExternalPlayers; ++player) {
                    real_wiimote_players_[player] = read_u32(body.data() + 4 * player);
                }
            }
        } else if (kind == ExternalControl::PlayerInput) {
            if (body.size() >= 2 + kInputBytes && body[0] < kExternalPlayers) {
                const int player = body[0];
                player_connected_[player] = body[1] != 0u;
                player_input_[player] = read_input(body.data() + 2);
            }
        } else if (kind == ExternalControl::RequestScreen) {
            if (!body.empty()) {
                if (body[0] == 0u) {
                    requested_screen_ = ScreenId::Top;
                } else if (body[0] == 1u) {
                    requested_screen_ = ScreenId::Bottom;
                } else {
                    requested_screen_.reset();
                }
                // Optional tail -- a consumer built before the size existed
                // sends only the screen byte, which reads as "no preference".
                if (body.size() >= 5) {
                    requested_max_width_ = static_cast<int>(static_cast<uint16_t>(
                        body[1] | (static_cast<uint16_t>(body[2]) << 8)));
                    requested_max_height_ = static_cast<int>(static_cast<uint16_t>(
                        body[3] | (static_cast<uint16_t>(body[4]) << 8)));
                } else {
                    requested_max_width_ = 0;
                    requested_max_height_ = 0;
                }
                // And the tail after that, which older consumers do not send
                // at all -- absent reads as "no opinion", leaving whatever
                // this producer was showing alone.
                if (body.size() >= 6 && body[5] == 0u) {
                    shown_screen_ = ScreenId::Top;
                } else if (body.size() >= 6 && body[5] == 1u) {
                    shown_screen_ = ScreenId::Bottom;
                } else {
                    shown_screen_.reset();
                }
                mirrored_screens_ = body.size() >= 7 ? static_cast<uint8_t>(body[6] & 3u) : 0u;
            }
        } else if (kind == ExternalControl::Pointer) {
            if (!body.empty()) {
                pointer_shown_ = body[0] != 0u;
            }
        } else if (kind == ExternalControl::Overlay) {
            if (body.size() >= 10 && overlay_available() &&
                body[1] < ExternalOverlayArea::kSlots) {
                overlay_visible_ = body[0] != 0u;
                overlay_takes_input_ = body[0] != 2u;
                overlay_slot_ = body[1];
                overlay_serial_ = static_cast<uint64_t>(read_u32(body.data() + 2)) |
                                  (static_cast<uint64_t>(read_u32(body.data() + 6)) << 32);
            }
        } else if (kind == ExternalControl::OverlayAnimation) {
            if (body.size() >= 12 && overlay_available() && (body[0] == 1u || body[0] == 2u) &&
                body[1] < ExternalOverlayArea::kSlots && body[2] < ExternalOverlayArea::kSlots) {
                animation_mode_ = static_cast<ExternalOverlayAnimation::Mode>(body[0]);
                animation_backdrop_slot_ = body[1];
                animation_contents_slot_ = body[2];
                animation_serial_ = static_cast<uint64_t>(read_u32(body.data() + 3)) |
                                    (static_cast<uint64_t>(read_u32(body.data() + 7)) << 32);
                animation_takes_input_ = body[11] != 0u;
                animation_pending_ = true;
                // Up from here on, as an Overlay would have it -- but with
                // nothing for take_overlay() until a picture of its own.
                overlay_visible_ = true;
                overlay_takes_input_ = animation_takes_input_;
                overlay_slot_ = -1;
            }
        } else if (kind == ExternalControl::OptionsWanted) {
            options_wanted_ = true;
        } else if (kind == ExternalControl::OptionChange) {
            BodyReader reader{body};
            std::string id = reader.text();
            const uint32_t choice = reader.u32();
            if (reader.ok && choice <= kMaxGraphicPackItems) {
                option_changes_.emplace_back(std::move(id), static_cast<int>(choice));
                if (option_changes_.size() > 64) option_changes_.erase(option_changes_.begin());
            }
        } else if (kind == ExternalControl::GameDialogsWanted) {
            if (!body.empty()) game_dialogs_wanted_ = body[0] != 0u;
        } else if (kind == ExternalControl::GameDialogAnswer) {
            BodyReader reader{body};
            ExternalGameDialogAnswer answer;
            answer.serial = reader.u32();
            answer.button = reader.u8();
            answer.text = reader.text();
            if (reader.ok && answer.text.size() <= kMaxDialogText) {
                game_dialog_answers_.push_back(std::move(answer));
                if (game_dialog_answers_.size() > 8) game_dialog_answers_.erase(game_dialog_answers_.begin());
            }
        } else if(kind==ExternalControl::AmiiboWriteResult) {
            if(body.size()==5 && body[4]<=1) {
                amiibo_write_results_.emplace_back(read_u32(body.data()),body[4]!=0);
                if(amiibo_write_results_.size()>4) amiibo_write_results_.erase(amiibo_write_results_.begin());
            }
        } else if (kind == ExternalControl::ScanAmiibo) {
            BodyReader reader{body};
            std::string path = reader.text();
            if (reader.ok && !path.empty()) {
                const bool physical=reader.at<body.size() && body.size()-reader.at==1 && body[reader.at]==1;
                amiibo_scans_.emplace_back(std::move(path),physical);
                if (amiibo_scans_.size() > 4) amiibo_scans_.erase(amiibo_scans_.begin());
            }
        } else if (kind == ExternalControl::GraphicPacksWanted) {
            graphic_packs_wanted_ = true;
        } else if (kind == ExternalControl::GraphicPackChange) {
            BodyReader reader{body};
            ExternalGraphicPackChange change;
            change.id = reader.text();
            const uint8_t what = reader.u8();
            change.enabled = reader.u8() != 0u;
            change.category = reader.text();
            change.preset = reader.text();
            if (reader.ok && what <= static_cast<uint8_t>(ExternalGraphicPackChange::Kind::Preset)) {
                change.kind = static_cast<ExternalGraphicPackChange::Kind>(what);
                graphic_pack_changes_.push_back(std::move(change));
                // Bounded like the pause requests.
                if (graphic_pack_changes_.size() > 64) {
                    graphic_pack_changes_.erase(graphic_pack_changes_.begin());
                }
            }
        } else if (kind == ExternalControl::Pause) {
            if (!body.empty()) {
                pause_requests_.push_back(body[0] != 0u);
                // Bounded: only the latest few can matter.
                if (pause_requests_.size() > 16) pause_requests_.erase(pause_requests_.begin());
            }
        } else if (kind == ExternalControl::Shutdown) {
            if (error != nullptr) *error = "the far end ended the session";
            return false;
        }
    }
    if (closed) {
        if (error != nullptr) *error = "the far end has gone";
        return false;
    }
    return true;
}

}  // namespace ds

#else  // __linux__ || _WIN32

namespace ds {

ExternalFrameLink::~ExternalFrameLink() = default;
void ExternalFrameLink::close() {}
std::string ExternalFrameLink::default_socket_path() { return std::string(); }

bool ExternalFrameLink::listen(const std::string&, std::string* error) {
    if (error != nullptr) *error = "this platform has no way to run a game beside this app";
    return false;
}
bool ExternalFrameLink::poll(std::string* error) {
    if (error != nullptr) *error = "nothing is listening";
    return false;
}
bool ExternalFrameLink::take_frame(ScreenId, ExternalFrame&) { return false; }
bool ExternalFrameLink::wait_for_message(int) const { return false; }
ExternalFrameLink::FrameCounts ExternalFrameLink::take_frame_counts(ScreenId) {
    return FrameCounts();
}
void ExternalFrameLink::take_audio(ScreenId, std::vector<int16_t>& out) { out.clear(); }
bool ExternalFrameLink::send_camera(bool,const ExternalCameraFrame&) { return false; }
void ExternalFrameProducer::send_camera_wanted(bool,uint32_t) {}
void ExternalFrameProducer::send_microphone_wanted(bool) {}
void ExternalFrameLink::send_microphone(bool, const int16_t*, std::size_t) {}
void ExternalFrameLink::request_reset() {}
void ExternalFrameLink::send_input(const ExternalInput&) {}
void ExternalFrameLink::request_screen(std::optional<ScreenId>, int, int,
                                       std::optional<ScreenId>, uint8_t) {}
bool ExternalFrameLink::take_rumble(bool&) { return false; }
void ExternalFrameLink::send_player_input(int, bool, const ExternalInput&) {}
void ExternalFrameLink::send_real_wiimote_players(const std::array<uint32_t, kExternalPlayers>&) {}
bool ExternalFrameLink::take_player_rumble(int&, bool&) { return false; }
bool ExternalFrameLink::accept_peer(std::string*) { return false; }
bool ExternalFrameLink::read_messages(std::string*) { return false; }
bool ExternalFrameLink::handle_message(ExternalControl, const std::vector<uint8_t>&, std::string*) {
    return false;
}
bool ExternalFrameLink::send_control(ExternalControl, const std::vector<uint8_t>&) { return false; }
bool ExternalFrameLink::publish_overlay(const uint8_t*, int, int, bool) { return false; }
bool ExternalFrameLink::publish_overlay_animation(ExternalOverlayAnimation::Mode, const uint8_t*, const uint8_t*, int,
                                                  int, bool) {
    return false;
}
void ExternalFrameLink::hide_overlay() {}
void ExternalFrameLink::send_overlay_state() {}
bool ExternalFrameLink::take_menu_key() { return false; }
void ExternalFrameLink::set_pointer_shown(bool) {}
bool ExternalFrameLink::take_overlay_tap(float&, float&, float&, float&) { return false; }
bool ExternalFrameLink::take_overlay_pointer(ExternalOverlayPointer&) { return false; }
void ExternalFrameLink::request_pause(bool) {}
bool ExternalFrameLink::take_pause_state(ExternalPauseState&) { return false; }
bool ExternalFrameLink::take_menu_keyboard(ExternalMenuKey&, bool&) { return false; }
void ExternalFrameLink::request_graphic_packs() {}
bool ExternalFrameLink::take_graphic_packs(std::vector<ExternalGraphicPack>&) { return false; }
void ExternalFrameLink::change_graphic_pack(const ExternalGraphicPackChange&) {}
void ExternalFrameLink::request_options() {}
bool ExternalFrameLink::take_options(std::vector<ExternalOption>&) { return false; }
void ExternalFrameLink::change_option(const std::string&, int) {}
void ExternalFrameLink::scan_amiibo(const std::string&,bool) {}
bool ExternalFrameLink::take_amiibo_write(ExternalAmiiboWrite&) { return false; }
void ExternalFrameLink::send_amiibo_write_result(uint32_t,bool) {}
bool ExternalFrameLink::take_amiibo_result(ExternalAmiiboResult&) { return false; }
void ExternalFrameLink::want_game_dialogs(bool) {}
bool ExternalFrameLink::take_game_dialog(ExternalGameDialog&) { return false; }
void ExternalFrameLink::answer_game_dialog(const ExternalGameDialogAnswer&) {}

ExternalFrameProducer::~ExternalFrameProducer() = default;
void ExternalFrameProducer::close() {}
bool ExternalFrameProducer::connect(const std::string&, const ExternalStreamInfo&,
                                    std::string* error) {
    if (error != nullptr) *error = "this platform has no way to hand frames to another program";
    return false;
}
bool ExternalFrameProducer::publish(ScreenId, uint64_t, const uint32_t*, int, int, int,
                                    std::string*, uint64_t) {
    return false;
}
bool ExternalFrameProducer::send_audio(ScreenId, const int16_t*, std::size_t, std::string*) {
    return false;
}
void ExternalFrameProducer::send_rumble(bool) {}
void ExternalFrameProducer::send_player_rumble(int, bool) {}
void ExternalFrameProducer::send_menu_key() {}
void ExternalFrameProducer::send_overlay_tap(float, float, float, float) {}
void ExternalFrameProducer::send_overlay_pointer(ExternalOverlayPointerKind, float, float, float) {}
bool ExternalFrameProducer::take_pause_request(bool&) { return false; }
void ExternalFrameProducer::send_pause_state(ExternalPauseState) {}
void ExternalFrameProducer::send_menu_keyboard(ExternalMenuKey, bool) {}
bool ExternalFrameProducer::take_graphic_packs_wanted() { return false; }
bool ExternalFrameProducer::take_graphic_pack_change(ExternalGraphicPackChange&) { return false; }
void ExternalFrameProducer::send_graphic_packs(const std::vector<ExternalGraphicPack>&) {}
bool ExternalFrameProducer::take_options_wanted() { return false; }
bool ExternalFrameProducer::take_option_change(std::string&, int&) { return false; }
void ExternalFrameProducer::send_options(const std::vector<ExternalOption>&) {}
bool ExternalFrameProducer::take_amiibo_scan(std::string&,bool*) { return false; }
bool ExternalFrameProducer::send_amiibo_write(const ExternalAmiiboWrite&) { return false; }
bool ExternalFrameProducer::take_amiibo_write_result(uint32_t,bool&) { return false; }
void ExternalFrameProducer::send_amiibo_result(ExternalAmiiboResult) {}
void ExternalFrameProducer::send_amiibo_reading(ExternalAmiiboReading) {}
void ExternalFrameProducer::send_real_wiimotes(const std::vector<ExternalRealWiimote>&) {}
void ExternalFrameProducer::send_game_dialog(const ExternalGameDialog&) {}
bool ExternalFrameProducer::take_game_dialog_answer(ExternalGameDialogAnswer&) { return false; }
bool ExternalFrameProducer::take_overlay(std::vector<uint8_t>&, int&, int&) { return false; }
bool ExternalFrameProducer::take_overlay_animation(ExternalOverlayAnimationFrames&) { return false; }
bool ExternalFrameProducer::poll(bool& out_reset_requested, std::string*) {
    out_reset_requested = false;
    return false;
}

}  // namespace ds

#endif

namespace ds {

uint64_t external_frame_clock_us() {
#if defined(_WIN32)
    // The performance counter, read directly: the two ends are built by
    // different compilers there, whose steady_clocks need not agree.
    static const long long frequency = [] {
        LARGE_INTEGER value{};
        ::QueryPerformanceFrequency(&value);
        return value.QuadPart > 0 ? value.QuadPart : 1;
    }();
    LARGE_INTEGER now{};
    ::QueryPerformanceCounter(&now);
    const long long ticks = now.QuadPart;
    return static_cast<uint64_t>((ticks / frequency) * 1000000 + (ticks % frequency) * 1000000 / frequency);
#else
    // steady_clock is CLOCK_MONOTONIC wherever the link exists, which every
    // process on the machine reads alike.
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count());
#endif
}

}  // namespace ds
