export module kamiwayland:display;
import :connection;
import :wire;
import std;

using std::uint16_t;
using std::uint32_t;
using std::uint8_t;

export namespace kamiwayland {

class Display;

template<typename T>
concept WaylandInterface = requires {
    { T::interface_name } -> std::convertible_to<std::string_view>;
    { T::interface_version } -> std::convertible_to<uint32_t>;
};

// wl_array argument. Untyped on the wire, so the element type comes from the call
// site via as<T>().
//
// Borrowed, like std::string_view: the bytes live in the event being dispatched and
// are gone when the handler returns. To keep them, copy the elements out with
// std::ranges::to<std::vector>() on as<T>().
class Array {
public:
    Array() = default;
    Array(std::span<const std::byte> bytes) noexcept : m_bytes(bytes) {}

    [[nodiscard]] std::span<const std::byte> bytes() const noexcept { return m_bytes; }

    // Elements are copied out one at a time, so nothing is assumed about the
    // payload's alignment. A trailing partial element cannot occur in a
    // well-formed message and is ignored.
    template<class T>
        requires std::is_trivially_copyable_v<T>
    class View {
    public:
        explicit View(std::span<const std::byte> b) noexcept : m_bytes(b) {}

        class iterator {
        public:
            using iterator_category = std::forward_iterator_tag;
            using value_type = T;
            using difference_type = std::ptrdiff_t;

            iterator() = default;
            iterator(const std::byte* p, const std::byte* end) noexcept : m_p(p), m_end(end) {}

            [[nodiscard]] T operator*() const noexcept {
                T v{};
                std::memcpy(&v, m_p, sizeof(T));
                return v;
            }
            iterator& operator++() noexcept {
                m_p += sizeof(T);
                return *this;
            }
            iterator operator++(int) noexcept {
                auto c = *this;
                ++*this;
                return c;
            }
            [[nodiscard]] bool operator==(const iterator& o) const noexcept {
                return left() < sizeof(T) ? o.left() < sizeof(T) : m_p == o.m_p;
            }

        private:
            [[nodiscard]] std::size_t left() const noexcept { return m_p && m_end > m_p ? static_cast<std::size_t>(m_end - m_p) : 0; }
            const std::byte*          m_p{};
            const std::byte*          m_end{};
        };

        [[nodiscard]] iterator begin() const noexcept { return {m_bytes.data(), m_bytes.data() + m_bytes.size()}; }
        [[nodiscard]] iterator end() const noexcept {
            auto e = m_bytes.data() + m_bytes.size();
            return {e, e};
        }
        [[nodiscard]] std::size_t size() const noexcept { return m_bytes.size() / sizeof(T); }
        [[nodiscard]] bool        empty() const noexcept { return size() == 0; }
        [[nodiscard]] T           operator[](std::size_t i) const noexcept {
            T v{};
            std::memcpy(&v, m_bytes.data() + i * sizeof(T), sizeof(T));
            return v;
        }

    private:
        std::span<const std::byte> m_bytes;
    };

    template<class T> [[nodiscard]] View<T> as() const noexcept { return View<T>{m_bytes}; }

private:
    std::span<const std::byte> m_bytes;
};

class Object {
public:
    // interface and event_fd_counts are passed, not virtual or looked up -
    // ~Object needs both after the derived part is gone (see unregister_object).
    // event_fd_counts[opcode] is how many 'h'-type arguments that event has;
    // {} (the default) means none of this interface's events carry any fds.
    Object(Display& display, uint32_t id, uint32_t version, std::string_view interface,
           std::span<const uint8_t> event_fd_counts = {});
    virtual ~Object();

    Object(const Object&) = delete;
    Object& operator=(const Object&) = delete;

    [[nodiscard]] uint32_t id() const noexcept { return m_id; }
    [[nodiscard]] uint32_t version() const noexcept { return m_version; }

    [[nodiscard]] std::string_view interface() const noexcept { return m_interface; }
    // Name of a code from this interface's error enum; empty if it declares none.
    [[nodiscard]] virtual std::string_view error_name(uint32_t) const noexcept { return {}; }

    virtual void dispatch(uint16_t opcode, std::span<const std::byte> payload) = 0;

    // True once the wire object is gone - either destroy() was sent, or the
    // compositor destroyed it by delivering a destructor event.
    [[nodiscard]] bool destroyed() const noexcept { return m_destroyed; }

protected:
    // The compositor has no opcode above the negotiated version - a bug, not a
    // runtime condition. For optional support, test the generated *_since constant
    // instead of calling straight into this.
    void version_check(uint32_t required, std::string_view request) const noexcept {
        if (m_version < required) {
            std::println(std::cerr, "kamiwayland: {}.{} requires version {}, but this object was bound at version {}", interface(), request,
                         required, m_version);
            std::abort();
        }
    }

    template<typename... Args> void send(uint16_t opcode, Args&&... args) {
        MsgBuf buf;
        if constexpr (sizeof...(args) > 0) (buf << ... << std::forward<Args>(args));
        do_send(opcode, buf);
    }

    template<WaylandInterface T> [[nodiscard]] std::unique_ptr<T> alloc_object(uint32_t ver) {
        return std::make_unique<T>(m_display, do_alloc_id(), ver);
    }

    // Hand an object the compositor will destroy to the Display, which reaps it
    // once destroyed() is set - or when this object is, if that comes first, so
    // a callback closure can safely capture `this` like any other handler here.
    void own_object(std::unique_ptr<Object> obj) { do_own(std::move(obj)); }

    Display&                  m_display;
    uint32_t                  m_id;
    uint32_t                  m_version;
    std::string_view          m_interface;
    std::span<const uint8_t>  m_event_fd_counts;
    bool                      m_destroyed = false;

private:
    void     do_send(uint16_t opcode, const MsgBuf& buf);
    uint32_t do_alloc_id();
    void     do_own(std::unique_ptr<Object> obj);
};

class Display {
public:
    [[nodiscard]] static std::expected<Display, std::string> connect() {
        return Connection::connect().transform([](Connection c) { return Display(std::move(c)); });
    }

    ~Display() = default;
    Display(const Display&) = delete;
    Display& operator=(const Display&) = delete;
    Display(Display&&) noexcept = default;

    template<WaylandInterface T> [[nodiscard]] std::unique_ptr<T> request_object(uint16_t opcode) {
        uint32_t id = alloc_id();
        MsgBuf   buf;
        buf << id;
        raw_send(1, opcode, buf.data(), {});
        return std::make_unique<T>(*this, id, T::interface_version);
    }

    [[nodiscard]] int  fd() const noexcept { return m_conn.fd(); }
    [[nodiscard]] bool has_buffered() const noexcept { return m_conn.has_buffered(); }

    [[nodiscard]] std::expected<void, std::string> dispatch_once() {
        auto msg = m_conn.recv_one();
        if (!msg) return std::unexpected(msg.error());

        // fds are consumed lazily via take_fd() during dispatch (FIFO across messages)
        if (msg->obj_id == 1) {
            handle_display_event(msg->opcode, msg->payload);
        } else if (auto it = m_objects.find(msg->obj_id); it != m_objects.end()) {
            it->second->dispatch(msg->opcode, msg->payload);
        } else if (auto zit = m_zombies.find(msg->obj_id); zit != m_zombies.end()) {
            // The object was destroyed locally (its id isn't reused until the
            // compositor's delete_id confirms it), but the wire doesn't know that -
            // this event, and any fds it carries, are already in flight and must
            // still be drained in order, or a later fd-bearing event gets handed
            // someone else's fd.
            if (msg->opcode < zit->second.size()) {
                for (uint8_t n = zit->second[msg->opcode]; n > 0; --n)
                    OwnedFd{take_fd()};
            } else {
                // Opcode beyond what this zombie's table knows - same "can't tell how
                // many fds it carried" problem as an unknown opcode on a live object.
                report_unknown_opcode("(destroyed object)", msg->obj_id, msg->opcode);
            }
        }
        if (!m_owned.empty()) std::erase_if(m_owned, [](const auto& p) { return p.second->destroyed(); });
        // After a wl_display.error the connection is permanently broken.
        if (m_error) return std::unexpected(*m_error);
        return {};
    }

    // Consume the next fd from the stream in arrival order.
    // Called by generated dispatch code for 'h'-type arguments.
    [[nodiscard]] int take_fd() noexcept { return m_conn.take_fd(); }

    [[nodiscard]] std::expected<void, std::string> roundtrip();

    // A collision means an id outlived its holder - ids are only reused once the
    // compositor frees them, so this is a bug. Abort instead of silently losing
    // dispatch for one side of it.
    void register_object(Object* obj) {
        auto [it, inserted] = m_objects.emplace(obj->id(), obj);
        if (!inserted) {
            std::println(std::cerr, "kamiwayland: object id {} is still live as {}, so {} cannot claim it", obj->id(),
                         it->second->interface(), obj->interface());
            std::abort();
        }
    }
    // event_fd_counts is the dying object's own table - see m_zombies below.
    void unregister_object(uint32_t id, std::span<const uint8_t> event_fd_counts) {
        m_objects.erase(id);
        if (!event_fd_counts.empty()) m_zombies.insert_or_assign(id, event_fd_counts);
    }

    // Reaped after dispatch returns, never during: the generated dispatch writes to
    // the object after the handler returns, so freeing it from inside the handler
    // would be a use-after-free. owner_id 0 means no scoping owner (the display's
    // own sync()) - real object ids start at 2, so forget_owned_by never matches it.
    void own(std::unique_ptr<Object> obj) { m_owned.emplace_back(0u, std::move(obj)); }
    void own(uint32_t owner_id, std::unique_ptr<Object> obj) { m_owned.emplace_back(owner_id, std::move(obj)); }

    // Called from ~Object() so a pending callback can never fire into a destroyed owner.
    void forget_owned_by(uint32_t owner_id) {
        std::erase_if(m_owned, [owner_id](const auto& p) { return p.first == owner_id; });
    }

    [[nodiscard]] uint32_t alloc_id() {
        if (!m_free_ids.empty()) {
            uint32_t id = m_free_ids.back();
            m_free_ids.pop_back();
            return id;
        }
        return m_next_id++;
    }

    void raw_send(uint32_t obj_id, uint16_t opcode, std::span<const std::byte> payload, std::span<const int> fds = {}) {
        // errors surface on next recv_one - deliberately not propagated here
        std::ignore = m_conn.send(obj_id, opcode, payload, fds);
    }

    // Unlike version_check's abort: this is the compositor's fault, not a local
    // bug, so it's reported through the same channel as wl_display.error instead.
    void report_unknown_opcode(std::string_view interface, uint32_t id, uint16_t opcode) {
        if (!m_error)
            m_error = std::format("{}#{}: received unknown opcode {} (protocol/version mismatch with compositor)", interface, id, opcode);
    }

    std::function<void(uint32_t obj_id, uint32_t code, std::string_view msg)> on_error;

private:
    explicit Display(Connection conn) : m_conn(std::move(conn)) {}

    void handle_display_event(uint16_t opcode, std::span<const std::byte> payload);

    Connection                                                m_conn;
    std::flat_map<uint32_t, Object*>                          m_objects;
    // Ids destroyed locally but not yet confirmed free by delete_id - see
    // dispatch_once's use of this and unregister_object's docs.
    std::flat_map<uint32_t, std::span<const uint8_t>>          m_zombies;
    std::vector<std::pair<uint32_t, std::unique_ptr<Object>>> m_owned;
    std::vector<uint32_t>                                     m_free_ids;
    std::optional<std::string>                                m_error;
    uint32_t                                                  m_next_id = 2;
};

inline MsgBuf& operator<<(MsgBuf& buf, Array a) {
    return buf << a.bytes();
}

// MsgBuf overloads for encoding object IDs in request arguments.
// Non-null Object& → its id. Object* → id or 0 for null (nullable object args).
inline MsgBuf& operator<<(MsgBuf& buf, const Object& obj) {
    return buf << obj.id();
}
inline MsgBuf& operator<<(MsgBuf& buf, const Object* obj) {
    return buf << (obj ? obj->id() : 0u);
}

} // namespace kamiwayland

// Definitions that require both Object and Display to be complete

namespace kamiwayland {

// Internal sync callback - not exported
struct SyncCallback final : Object {
    static constexpr std::string_view interface_name = "wl_callback";
    static constexpr uint32_t         interface_version = 1;
    bool                              done = false;
    SyncCallback(Display& d, uint32_t id, uint32_t ver) : Object(d, id, ver, interface_name) {}
    void dispatch(uint16_t opcode, std::span<const std::byte>) override {
        if (opcode == 0) {
            done = true;
            m_destroyed = true;
        }
    }
};

inline Object::Object(Display& d, uint32_t id, uint32_t version, std::string_view iface,
                      std::span<const uint8_t> event_fd_counts)
    : m_display(d)
    , m_id(id)
    , m_version(version)
    , m_interface(iface)
    , m_event_fd_counts(event_fd_counts) {
    d.register_object(this);
}

inline Object::~Object() {
    m_display.forget_owned_by(m_id);
    m_display.unregister_object(m_id, m_event_fd_counts);
}

inline void Object::do_send(uint16_t opcode, const MsgBuf& buf) {
    m_display.raw_send(m_id, opcode, buf.data(), buf.fds());
}

inline uint32_t Object::do_alloc_id() {
    return m_display.alloc_id();
}

inline void Object::do_own(std::unique_ptr<Object> obj) {
    m_display.own(m_id, std::move(obj));
}

inline std::expected<void, std::string> Display::roundtrip() {
    auto cb = request_object<SyncCallback>(0);
    while (!cb->done)
        if (auto r = dispatch_once(); !r) return r;
    return {};
}

inline void Display::handle_display_event(uint16_t opcode, std::span<const std::byte> payload) {
    wire::SpanReader s(payload);
    switch (opcode) {
        case 0: { // wl_display::error - connection is permanently broken
            auto id = wire::read<uint32_t>(s);
            auto code = wire::read<uint32_t>(s);
            auto msg = wire::read<std::string>(s);
            // A bare id means nothing to whoever reads m_error - name the interface too.
            std::string_view iface = "unknown-object", ename;
            if (auto it = m_objects.find(id); it != m_objects.end()) {
                iface = it->second->interface();
                ename = it->second->error_name(code);
            }
            m_error = ename.empty() ? std::format("{} (id {}) error {}: {}", iface, id, code, msg)
                                    : std::format("{} (id {}) error {} ({}): {}", iface, id, code, ename, msg);
            if (on_error) on_error(id, code, *m_error);
            break;
        }
        case 1: { // wl_display::delete_id - ID safe to reuse
            uint32_t id = wire::read<uint32_t>(s);
            m_objects.erase(id);
            m_zombies.erase(id);
            m_free_ids.push_back(id);
            break;
        }
    }
}

} // namespace kamiwayland