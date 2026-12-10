module;
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <cerrno>
#include <cstring>

export module kamiwayland:connection;
import std;

using std::uint16_t;
using std::uint32_t;

export namespace kamiwayland {

// A received descriptor. Events carry fds the client must close, so one arrives
// already owned instead of as a bare int no one is responsible for closing - an
// unhandled event then closes it instead of leaking it. Fd (wire) is the outbound
// direction and stays a borrowed int: the wire writes it and does not own it.
class OwnedFd {
public:
    OwnedFd() = default;
    explicit OwnedFd(int fd) noexcept : m_fd(fd) {}
    ~OwnedFd() { reset(); }

    OwnedFd(const OwnedFd&) = delete;
    OwnedFd& operator=(const OwnedFd&) = delete;
    OwnedFd(OwnedFd&& o) noexcept : m_fd(std::exchange(o.m_fd, -1)) {}
    OwnedFd& operator=(OwnedFd&& o) noexcept {
        if (this != &o) {
            reset();
            m_fd = std::exchange(o.m_fd, -1);
        }
        return *this;
    }

    [[nodiscard]] int      get() const noexcept { return m_fd; }
    [[nodiscard]] explicit operator bool() const noexcept { return m_fd >= 0; }
    [[nodiscard]] int      release() noexcept { return std::exchange(m_fd, -1); }
    void                   reset() noexcept {
        if (m_fd >= 0) ::close(std::exchange(m_fd, -1));
    }

private:
    int m_fd = -1;
};

class Connection {
public:
    struct Message {
        uint32_t               obj_id;
        uint16_t               opcode;
        std::vector<std::byte> payload;
    };

    Connection() = default;
    ~Connection() {
        if (m_fd >= 0) ::close(m_fd);
        close_pending_fds();
    }

    Connection(const Connection&) = delete;
    Connection& operator=(const Connection&) = delete;

    Connection(Connection&& o) noexcept
        : m_fd(std::exchange(o.m_fd, -1))
        , m_recv_buf(std::move(o.m_recv_buf))
        , m_recv_head(std::exchange(o.m_recv_head, 0))
        , m_fd_queue(std::move(o.m_fd_queue))
        , m_fd_head(std::exchange(o.m_fd_head, 0)) {}

    Connection& operator=(Connection&& o) noexcept {
        if (this != &o) {
            if (m_fd >= 0) ::close(m_fd);
            close_pending_fds();
            m_fd = std::exchange(o.m_fd, -1);
            m_recv_buf = std::move(o.m_recv_buf);
            m_recv_head = std::exchange(o.m_recv_head, 0);
            m_fd_queue = std::move(o.m_fd_queue);
            m_fd_head = std::exchange(o.m_fd_head, 0);
        }
        return *this;
    }

    [[nodiscard]] static std::expected<Connection, std::string> connect() {
        const char* display = std::getenv("WAYLAND_DISPLAY");
        if (!display) display = "wayland-0";

        std::string path;
        if (display[0] == '/') {
            path = display;
        } else {
            const char* runtime = std::getenv("XDG_RUNTIME_DIR");
            if (!runtime) return std::unexpected("XDG_RUNTIME_DIR not set");
            path = std::string(runtime) + '/' + display;
        }

        int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0) return std::unexpected(std::format("socket: {}", ::strerror(errno)));

        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        if (path.size() >= sizeof(addr.sun_path)) {
            ::close(fd);
            return std::unexpected("socket path too long");
        }
        std::ranges::copy(path, addr.sun_path);

        if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
            auto err = std::format("connect {}: {}", path, ::strerror(errno));
            ::close(fd);
            return std::unexpected(std::move(err));
        }

        return Connection(fd);
    }

    [[nodiscard]] std::expected<void, std::string> send(uint32_t obj_id, uint16_t opcode, std::span<const std::byte> payload,
                                                        std::span<const int> fds = {}) {
        if (payload.size() > max_msg_size - 8)
            return std::unexpected(std::format("message too large: {} payload bytes (max {})", payload.size(), max_msg_size - 8));
        if (payload.size() % 4 != 0) return std::unexpected(std::format("unaligned payload size: {}", payload.size()));

        std::array<uint32_t, 2> header{obj_id, (static_cast<uint32_t>(payload.size() + 8) << 16) | opcode};

        std::array<iovec, 2> iov{};
        iov[0].iov_base = header.data();
        iov[0].iov_len = 8;
        iov[1].iov_base = const_cast<std::byte*>(payload.data());
        iov[1].iov_len = payload.size();
        std::size_t iov_start = 0;
        std::size_t iov_count = payload.empty() ? 1 : 2;

        std::vector<std::byte> cmsg_buf;
        // A stream socket only barriers ancillary data against whatever bytes a
        // single sendmsg() call actually accepts, so the fds travel with the
        // first call that transmits anything and must not be attached again on
        // a retry for the remainder.
        bool attach_fds = !fds.empty();

        while (iov_start < iov_count) {
            msghdr msg{};
            msg.msg_iov = iov.data() + iov_start;
            msg.msg_iovlen = iov_count - iov_start;

            if (attach_fds) {
                cmsg_buf.resize(CMSG_SPACE(fds.size() * sizeof(int)));
                msg.msg_control = cmsg_buf.data();
                msg.msg_controllen = cmsg_buf.size();
                auto* cmsg = CMSG_FIRSTHDR(&msg);
                cmsg->cmsg_level = SOL_SOCKET;
                cmsg->cmsg_type = SCM_RIGHTS;
                cmsg->cmsg_len = CMSG_LEN(fds.size() * sizeof(int));
                std::memcpy(CMSG_DATA(cmsg), fds.data(), fds.size() * sizeof(int));
            }

            const ssize_t n = ::sendmsg(m_fd, &msg, MSG_NOSIGNAL);
            if (n < 0) {
                // Per sendmsg(2), EINTR before any data was transmitted - nothing to
                // advance, and the fds (if any) never left, so retry as-is.
                if (errno == EINTR) continue;
                return std::unexpected(std::format("sendmsg: {}", ::strerror(errno)));
            }
            attach_fds = false;

            auto remaining = static_cast<std::size_t>(n);
            while (remaining > 0 && iov_start < iov_count) {
                iovec& e = iov[iov_start];
                if (remaining < e.iov_len) {
                    e.iov_base = static_cast<char*>(e.iov_base) + remaining;
                    e.iov_len -= remaining;
                    remaining = 0;
                } else {
                    remaining -= e.iov_len;
                    ++iov_start;
                }
            }
        }

        return {};
    }

    [[nodiscard]] std::expected<Message, std::string> recv_one() {
        while (m_recv_buf.size() - m_recv_head < 8) {
            if (auto r = recv_some(); !r) return std::unexpected(r.error());
        }

        auto read_u32 = [&](std::size_t off) noexcept {
            uint32_t v;
            std::memcpy(&v, m_recv_buf.data() + m_recv_head + off, 4);
            return v;
        };

        const uint32_t obj_id = read_u32(0);
        const uint32_t size_op = read_u32(4);
        const uint16_t opcode = static_cast<uint16_t>(size_op & 0xFFFFu);
        const uint32_t msg_size = size_op >> 16;

        if (!valid_size(msg_size)) return std::unexpected(std::format("malformed message: size={}", msg_size));

        while (m_recv_buf.size() - m_recv_head < msg_size) {
            if (auto r = recv_some(); !r) return std::unexpected(r.error());
        }

        Message out;
        out.obj_id = obj_id;
        out.opcode = opcode;
        out.payload = std::vector<std::byte>(m_recv_buf.data() + m_recv_head + 8, m_recv_buf.data() + m_recv_head + msg_size);
        // fds are NOT assigned per-message; they stay in m_fd_queue and are
        // consumed lazily via take_fd() in the order they appear in the stream.

        m_recv_head += msg_size;
        return out;
    }

    [[nodiscard]] int  fd() const noexcept { return m_fd; }
    [[nodiscard]] bool has_buffered() const noexcept {
        const auto avail = m_recv_buf.size() - m_recv_head;
        if (avail < 8) return false;
        uint32_t size_op;
        std::memcpy(&size_op, m_recv_buf.data() + m_recv_head + 4, 4);
        const uint32_t size = size_op >> 16;
        // An invalid header is ready for recv_one() to report immediately.
        return !valid_size(size) || avail >= size;
    }

    // Consume the next fd from the stream in arrival order.
    // Call this for each 'h'-type argument when dispatching events.
    [[nodiscard]] int take_fd() noexcept {
        if (m_fd_head >= m_fd_queue.size()) return -1;
        int fd = m_fd_queue[m_fd_head++];
        // Compact when fully drained - keeps vector contiguous, avoids repeated allocs.
        if (m_fd_head == m_fd_queue.size()) {
            m_fd_queue.clear();
            m_fd_head = 0;
        }
        return fd;
    }

private:
    friend class Display;
    static constexpr uint32_t max_msg_size = 4096; // libwayland's WL_MAX_MESSAGE_SIZE, including the header
    static constexpr bool     valid_size(uint32_t size) { return size >= 8 && size <= max_msg_size && size % 4 == 0; }

    void close_pending_fds() noexcept {
        for (int fd : std::span(m_fd_queue).subspan(m_fd_head))
            ::close(fd);
    }

    std::span<const int> pending_fds() const noexcept { return std::span(m_fd_queue).subspan(m_fd_head); }

    void shutdown() noexcept { ::shutdown(m_fd, SHUT_RDWR); }

    std::expected<void, std::string> read_available() { return recv_some(MSG_DONTWAIT); }

    explicit Connection(int fd) : m_fd(fd) {}

    [[nodiscard]] std::expected<void, std::string> recv_some(int flags = 0) {
        if (m_recv_head > 0) {
            m_recv_buf.erase(m_recv_buf.begin(), m_recv_buf.begin() + m_recv_head);
            m_recv_head = 0;
        }

        std::array<char, 4096>                                          buf{};
        alignas(cmsghdr) std::array<char, CMSG_SPACE(28 * sizeof(int))> cmsg_buf{};

        iovec  iov{.iov_base = buf.data(), .iov_len = buf.size()};
        msghdr hdr{.msg_name = nullptr,
                   .msg_namelen = 0,
                   .msg_iov = &iov,
                   .msg_iovlen = 1,
                   .msg_control = cmsg_buf.data(),
                   .msg_controllen = cmsg_buf.size(),
                   .msg_flags = 0};

        ssize_t n;
        do {
            hdr.msg_controllen = cmsg_buf.size();
            hdr.msg_flags = 0;
            n = ::recvmsg(m_fd, &hdr, MSG_CMSG_CLOEXEC | flags);
        } while (n < 0 && errno == EINTR);
        if (n < 0 && (flags & MSG_DONTWAIT) && (errno == EAGAIN || errno == EWOULDBLOCK)) return {};
        if (n < 0) return std::unexpected(std::format("recvmsg: {}", ::strerror(errno)));
        if (n == 0) return std::unexpected("connection closed by compositor");

        // A truncated SCM_RIGHTS message still transfers the descriptors that fit.
        for (cmsghdr* cmsg = CMSG_FIRSTHDR(&hdr); cmsg; cmsg = CMSG_NXTHDR(&hdr, cmsg)) {
            if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS) {
                const auto  n_fds = (cmsg->cmsg_len - CMSG_LEN(0)) / sizeof(int);
                const auto* data = reinterpret_cast<const int*>(CMSG_DATA(cmsg));
                if (hdr.msg_flags & MSG_CTRUNC) {
                    for (int fd : std::span{data, n_fds})
                        ::close(fd);
                } else {
                    m_fd_queue.append_range(std::span{data, n_fds});
                }
            }
        }

        if (hdr.msg_flags & MSG_CTRUNC)
            return std::unexpected("recvmsg: ancillary data (file descriptors) truncated, control buffer too small");
        m_recv_buf.append_range(std::span{reinterpret_cast<const std::byte*>(buf.data()), static_cast<size_t>(n)});
        return {};
    }

    int                    m_fd = -1;
    std::vector<std::byte> m_recv_buf;
    size_t                 m_recv_head = 0;
    std::vector<int>       m_fd_queue;
    size_t                 m_fd_head = 0;
};

} // namespace kamiwayland
