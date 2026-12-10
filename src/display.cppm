export module kamiwayland;
export import :connection;
export import :wire;
import std;

using std::uint16_t;
using std::uint32_t;
using std::uint8_t;

namespace kamiwayland {

bool client_trace_enabled() {
    const char* env = std::getenv("WAYLAND_DEBUG");
    if (!env) return false;
    for (auto part : std::string_view(env) | std::views::split(',')) {
        const std::string_view token(part);
        if (token == "1" || token == "client") return true;
    }
    return false;
}

} // namespace kamiwayland

export namespace kamiwayland {

class Display;

template<typename T>
concept WaylandInterface = requires {
    { T::interface_name } -> std::convertible_to<std::string_view>;
    { T::interface_version } -> std::convertible_to<uint32_t>;
};

template<class Registry> struct GlobalAnnouncement {
    std::reference_wrapper<Registry> registry;
    uint32_t                         name;
    std::string                      interface;
    uint32_t                         version;

    template<WaylandInterface T> [[nodiscard]] bool matches(uint32_t min_version = 1) const noexcept {
        return interface == T::interface_name && std::min(version, T::interface_version) >= min_version;
    }
};

// One selected binding from a single registry. A failed match preserves it.
template<WaylandInterface T> class Global {
    std::unique_ptr<T> m_proxy;
    uint32_t           m_name{};

    template<class Registry> bool bind(const GlobalAnnouncement<Registry>& global) {
        auto proxy = global.registry.get().template bind<T>(global.name, global.version);
        m_name = global.name;
        m_proxy = std::move(proxy);
        return true;
    }

public:
    template<class Registry> bool try_bind(const GlobalAnnouncement<Registry>& global, uint32_t min_version = 1) {
        return !m_proxy && try_replace(global, min_version);
    }

    template<class Registry>
        requires requires(const Registry& r) { r.globals(); }
    bool try_bind(const Registry& registry, uint32_t min_version = 1) {
        if (m_proxy) return false;
        for (const auto& global : registry.globals())
            if (global.template matches<T>(min_version)) return bind(global);
        return false;
    }

    template<class Registry> bool try_replace(const GlobalAnnouncement<Registry>& global, uint32_t min_version = 1) {
        if (!global.template matches<T>(min_version)) return false;
        const auto available = global.registry.get().globals();
        const auto it = std::ranges::find(available, global.name, &GlobalAnnouncement<Registry>::name);
        return it != available.end() && it->template matches<T>(min_version) && bind(*it);
    }

    bool remove(uint32_t name) {
        if (!m_proxy || m_name != name) return false;
        m_proxy.reset();
        return true;
    }

    [[nodiscard]] explicit operator bool() const noexcept { return bool(m_proxy); }
    [[nodiscard]] T*       get() const noexcept { return m_proxy.get(); }
    T*                     operator->() const noexcept { return m_proxy.get(); }
    T&                     operator*() const noexcept { return *m_proxy; }
};

template<class... Args> class EventHandler {
    using Function = std::function<void(Args...)>;
    struct Binding {
        Function                  fn;
        std::unique_ptr<Binding>* retire_to = nullptr;
    };
    std::unique_ptr<Binding> m_binding;

    // When the slot releases an executing binding, its outermost invocation
    // becomes the owner. Nested calls borrow the same callable and captures.
    struct Invocation {
        Binding&                 binding;
        std::unique_ptr<Binding> retired;

        explicit Invocation(Binding& b) : binding(b) {
            if (!b.retire_to) b.retire_to = &retired;
        }
        ~Invocation() {
            if (binding.retire_to == &retired) binding.retire_to = nullptr;
        }
    };

    void replace(std::unique_ptr<Binding> next) noexcept {
        m_binding.swap(next);
        if (next && next->retire_to) *next->retire_to = std::move(next);
    }

public:
    EventHandler() = default;
    EventHandler(const EventHandler& other) : m_binding(other ? std::make_unique<Binding>(other.m_binding->fn) : nullptr) {}
    EventHandler(EventHandler&&) noexcept = default;
    EventHandler& operator=(EventHandler other) noexcept {
        m_binding.swap(other.m_binding);
        return *this;
    }
    ~EventHandler() { replace(nullptr); }

    EventHandler& operator=(Function fn) {
        replace(fn ? std::make_unique<Binding>(std::move(fn)) : nullptr);
        return *this;
    }
    EventHandler& operator=(std::nullptr_t) noexcept {
        replace(nullptr);
        return *this;
    }
    explicit operator bool() const noexcept { return bool(m_binding); }
    void     operator()(Args... args) const {
        if (auto* b = m_binding.get()) {
            Invocation call(*b);
            b->fn(std::forward<Args>(args)...);
        }
    }
};

// A proxy dispatches its XML payload with the sender as the first argument.
template<class Sender, class... Payload> class ObjectEventHandler : public EventHandler<Sender&, Payload...> {
protected:
    using Slot = EventHandler<Sender&, Payload...>;

    template<class F, class Adapter> void assign_adapted(F fn, Adapter adapt) {
        if constexpr (requires { fn == nullptr; }) {
            if (fn == nullptr) {
                Slot::operator=(nullptr);
                return;
            }
        }
        Slot::operator=(
            [fn = std::move(fn), adapt](Sender & sender, Payload... args) mutable { adapt(fn, sender, std::forward<Payload>(args)...); });
    }

public:
    using Slot::operator=;

    template<class F>
        requires(!std::invocable<F&, Sender&, Payload...>) && std::invocable<F&, Payload...>
    ObjectEventHandler& operator=(F fn) {
        assign_adapted(std::move(fn), [](F& f, Sender&, Payload... args) { std::invoke(f, std::forward<Payload>(args)...); });
        return *this;
    }
};

template<class Registry> class GlobalEventHandler : public ObjectEventHandler<Registry, uint32_t, std::string_view, uint32_t> {
    using Base = ObjectEventHandler<Registry, uint32_t, std::string_view, uint32_t>;
    using Slot = typename Base::Slot;

public:
    using Slot::operator=;

    template<class F>
        requires(!std::invocable<F&, Registry&, uint32_t, std::string_view, uint32_t>) &&
                (std::invocable<F&, GlobalAnnouncement<Registry>> || std::invocable<F&, uint32_t, std::string_view, uint32_t>)
    GlobalEventHandler& operator=(F fn) {
        if constexpr (std::invocable<F&, GlobalAnnouncement<Registry>>) {
            this->assign_adapted(std::move(fn), [](F& f, Registry& reg, uint32_t name, std::string_view iface, uint32_t version) {
                std::invoke(f, GlobalAnnouncement<Registry>{reg, name, std::string(iface), version});
            });
        } else {
            Base::operator=(std::move(fn));
        }
        return *this;
    }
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
    class View : public std::ranges::view_interface<View<T>> {
    public:
        explicit View(std::span<const std::byte> b) noexcept : m_bytes(b) {}

        class iterator {
        public:
            using iterator_concept = std::forward_iterator_tag;
            using iterator_category = std::input_iterator_tag;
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
    // After the proxy is destroyed, the display uses event_fd_counts[opcode] to drain
    // descriptors from in-flight events. An empty table means no event carries descriptors.
    Object(Display& display, uint32_t id, uint32_t version, std::string_view interface, std::span<const uint8_t> event_fd_counts = {});
    virtual ~Object();

    Object(const Object&) = delete;
    Object& operator=(const Object&) = delete;

    [[nodiscard]] uint32_t id() const noexcept { return m_id; }
    [[nodiscard]] uint32_t version() const noexcept { return m_version; }

    [[nodiscard]] std::string_view interface() const noexcept { return m_interface; }
    // Name of a code from this interface's error enum; empty if it declares none.
    [[nodiscard]] virtual std::string_view error_name(uint32_t) const noexcept { return {}; }

    virtual void dispatch(uint16_t opcode, std::span<const std::byte> payload) = 0;

    // A retired proxy can no longer send requests or be used as an object argument.
    [[nodiscard]] bool destroyed() const noexcept { return m_destroyed; }

protected:
    // Each generated C++ proxy class has its own identity, even when two
    // independently generated modules describe the same protocol interface.
    template<class T> static inline constexpr char proxy_tag = 0;
    virtual const void*                            proxy_type() const noexcept { return nullptr; }

    struct TraceMessage {
        std::string_view name, signature;
    };
    virtual TraceMessage trace_message(bool, uint16_t) const noexcept { return {}; }

    // Generated requests check the version before writing the opcode.
    void version_check(uint32_t required, std::string_view request) const noexcept {
        if (m_version < required) {
            std::println(std::cerr, "kamiwayland: {}.{} requires version {}, but this object was bound at version {}", interface(), request,
                         required, m_version);
            std::abort();
        }
    }

    template<typename... Args> void send(uint16_t opcode, Args&&... args) {
        if (!(valid_argument(args) && ...)) return;
        MsgBuf buf;
        if constexpr (sizeof...(args) > 0) (buf << ... << std::forward<Args>(args));
        do_send(opcode, buf);
    }

    template<typename... Args> void send_destructor(uint16_t opcode, Args&&... args) {
        send(opcode, std::forward<Args>(args)...);
        retire();
    }
    void retire();

    template<WaylandInterface T> [[nodiscard]] std::unique_ptr<T> alloc_object(uint32_t ver) {
        return std::make_unique<T>(m_display, do_alloc_id(), ver);
    }

    // Hand an object the compositor will destroy to the Display, which reaps it
    // once destroyed() is set - or when this object is, if that comes first, so
    // a callback closure can safely capture `this` like any other handler here.
    void own_object(std::unique_ptr<Object> obj) { do_own(std::move(obj)); }

    Display&                 m_display;
    uint32_t                 m_id;
    uint32_t                 m_version;
    std::string_view         m_interface;
    std::span<const uint8_t> m_event_fd_counts;
    bool                     m_destroyed = false;

private:
    friend class Display;
    void                   require_live() const;
    bool                   same_display(const Object* arg) const;
    bool                   valid_string(std::optional<std::string_view> text) const;
    template<class T> bool valid_argument(const T& arg) const {
        if constexpr (std::is_convertible_v<const T&, const Object&>)
            return same_display(&arg);
        else if constexpr (std::is_convertible_v<T, const Object*>)
            return same_display(arg);
        else if constexpr (std::is_convertible_v<const T&, std::optional<std::string_view>>)
            return valid_string(arg);
        else
            return true;
    }
    void     do_send(uint16_t opcode, const MsgBuf& buf);
    uint32_t do_alloc_id();
    void     do_own(std::unique_ptr<Object> obj);
};

class Display {
public:
    explicit Display(Connection conn) : m_conn(std::move(conn)) {}

    [[nodiscard]] static std::expected<Display, std::string> connect() {
        auto conn = Connection::connect();
        if (!conn) return std::unexpected(std::move(conn).error());
        return std::expected<Display, std::string>(std::in_place, std::move(*conn));
    }

    ~Display() {
        decltype(m_owned) pending;
        pending.swap(m_owned);
    }
    Display(const Display&) = delete;
    Display& operator=(const Display&) = delete;
    // Live proxies refer to this display by address.
    Display(Display&&) = delete;
    Display& operator=(Display&&) = delete;

    template<WaylandInterface T> [[nodiscard]] std::unique_ptr<T> request_object(uint16_t opcode) {
        uint32_t id = alloc_id();
        MsgBuf   buf;
        buf << id;
        raw_send(1, opcode, buf.data(), {});
        return std::make_unique<T>(*this, id, T::interface_version);
    }

    [[nodiscard]] int  fd() const noexcept { return m_conn.fd(); }
    [[nodiscard]] bool has_buffered() const noexcept { return m_conn.has_buffered(); }

    // Service one batch without waiting for input. A partial event stays buffered
    // for the next readable notification. One read bounds work per host-loop turn.
    [[nodiscard]] std::expected<void, std::string> dispatch_available() {
        if (m_error) return std::unexpected(*m_error);
        if (!has_buffered()) {
            if (auto r = m_conn.read_available(); !r) return transport_failure(std::move(r.error()));
        }
        while (has_buffered()) {
            if (auto r = dispatch_once(); !r) return r;
        }
        return {};
    }

    [[nodiscard]] std::expected<void, std::string> dispatch_once() {
        if (m_error) return std::unexpected(*m_error);
        auto msg = m_conn.recv_one();
        if (!msg) return transport_failure(std::move(msg.error()));

        if (m_trace) trace(false, msg->obj_id, msg->opcode, msg->payload, m_conn.pending_fds());
        // fds are consumed lazily via take_fd() during dispatch (FIFO across messages)
        ++m_dispatch_depth;
        if (msg->obj_id == 1) {
            handle_display_event(msg->opcode, msg->payload);
        } else if (auto it = m_objects.find(msg->obj_id); it != m_objects.end()) {
            it->second->dispatch(msg->opcode, msg->payload);
        } else if (auto zit = m_zombies.find(msg->obj_id); zit != m_zombies.end() && !zit->second.empty()) {
            // Drain descriptors from in-flight events in socket order.
            if (msg->opcode < zit->second.size()) {
                for (uint8_t n = zit->second[msg->opcode]; n > 0; --n)
                    OwnedFd{take_fd()};
            } else {
                report_unknown_opcode("(destroyed object)", msg->obj_id, msg->opcode);
            }
        }
        if (--m_dispatch_depth == 0) discard_owned([](const auto& p) { return p.second->destroyed(); });
        // After a wl_display.error the connection is permanently broken.
        if (m_error) return std::unexpected(*m_error);
        return {};
    }

    template<WaylandInterface T> std::unique_ptr<T> create_event_object(uint32_t id, uint32_t version) {
        if (id < server_id_start || m_objects.contains(id)) {
            m_error = std::format("invalid new id {} for {}", id, T::interface_name);
            return {};
        }
        return std::make_unique<T>(*this, id, version);
    }

    template<class T> T* read_event_object(wire::SpanReader& reader, bool nullable) {
        const auto id = wire::read<uint32_t>(reader);
        if (!reader.ok()) return nullptr;
        if (id == 0 && nullable) return nullptr;
        if (id != 0) {
            if (auto it = m_objects.find(id); it != m_objects.end()) {
                auto* obj = it->second;
                if (obj->proxy_type() == &Object::proxy_tag<T>) return obj->destroyed() ? nullptr : static_cast<T*>(obj);
            } else if (m_zombies.contains(id)) {
                return nullptr;
            }
        }
        m_error = std::format("invalid object argument: expected {}, received id {}", T::interface_name, id);
        reader.invalidate();
        return nullptr;
    }

    // Consume the next fd from the stream in arrival order.
    // Called by generated dispatch code for 'h'-type arguments.
    [[nodiscard]] int take_fd() noexcept { return m_conn.take_fd(); }

    [[nodiscard]] std::expected<void, std::string> roundtrip();

    // Each live wire ID identifies exactly one proxy on this display.
    void register_object(Object* obj) {
        if (obj->id() >= server_id_start) m_zombies.erase(obj->id());
        auto [it, inserted] = m_objects.emplace(obj->id(), obj);
        if (!inserted) {
            std::println(std::cerr, "kamiwayland: object id {} is still live as {}, so {} cannot claim it", obj->id(),
                         it->second->interface(), obj->interface());
            std::abort();
        }
    }
    // event_fd_counts is the dying object's own table - see m_zombies below.
    void unregister_object(Object& object, std::span<const uint8_t> event_fd_counts) {
        const auto id = object.id();
        const auto it = m_objects.find(id);
        // A nested dispatch may already have processed delete_id and reused the id.
        if (it == m_objects.end() || it->second != &object) return;
        m_objects.erase(it);
        forget_owned_by(id);
        m_zombies.insert_or_assign(id, event_fd_counts);
    }

    // Owner id zero is reserved for display-scoped callbacks such as sync().
    void own(std::unique_ptr<Object> obj) { m_owned.emplace_back(0u, std::move(obj)); }
    void own(uint32_t owner_id, std::unique_ptr<Object> obj) { m_owned.emplace_back(owner_id, std::move(obj)); }

    void forget_owned_by(uint32_t owner_id) {
        discard_owned([owner_id](const auto& p) { return p.first == owner_id; });
    }

    [[nodiscard]] uint32_t alloc_id() {
        if (!m_free_ids.empty()) {
            uint32_t id = m_free_ids.back();
            m_free_ids.pop_back();
            return id;
        }
        if (m_next_id == server_id_start) {
            std::println(std::cerr, "kamiwayland: client object IDs exhausted");
            std::abort();
        }
        return m_next_id++;
    }

    void raw_send(uint32_t obj_id, uint16_t opcode, std::span<const std::byte> payload, std::span<const int> fds = {}) {
        if (m_error) return;
        if (auto r = m_conn.send(obj_id, opcode, payload, fds); !r)
            transport_failure(std::format("request on object {} (opcode {}): {}", obj_id, opcode, r.error()));
        else if (m_trace)
            trace(true, obj_id, opcode, payload, fds);
    }

    void report_unknown_opcode(std::string_view interface, uint32_t id, uint16_t opcode) {
        if (!m_error)
            m_error = std::format("{}#{}: received unknown opcode {} (protocol/version mismatch with compositor)", interface, id, opcode);
    }

    EventHandler<uint32_t, uint32_t, std::string_view> on_error;

private:
    // An Object destructor can cancel its own children. Detach every match
    // before destructors run so nested cancellation sees a consistent registry.
    template<class Predicate> void discard_owned(Predicate matches) {
        std::vector<std::unique_ptr<Object>> retired;
        std::erase_if(m_owned, [&](auto& entry) {
            if (!matches(entry)) return false;
            retired.push_back(std::move(entry.second));
            return true;
        });
    }

    static constexpr uint32_t server_id_start = 0xff000000u;
    unsigned                  m_dispatch_depth = 0;
    friend class Object;
    // A failed request may have allocated a proxy or sent part of a message.
    // Shut down the socket so an external loop observes failure even on an idle display.
    std::unexpected<std::string> transport_failure(std::string reason) {
        m_error = std::move(reason);
        m_conn.shutdown();
        return std::unexpected(*m_error);
    }

    void trace(bool outgoing, uint32_t id, uint16_t opcode, std::span<const std::byte> payload, std::span<const int> fds) const;
    void handle_display_event(uint16_t opcode, std::span<const std::byte> payload);

    const bool                       m_trace = client_trace_enabled();
    Connection                       m_conn;
    std::optional<std::string>       m_error;
    std::flat_map<uint32_t, Object*> m_objects;
    // In-flight events may name a retired proxy. Keep its FD counts until
    // delete_id for client IDs or the next new_id for the same server ID.
    std::flat_map<uint32_t, std::span<const uint8_t>>         m_zombies;
    std::vector<std::pair<uint32_t, std::unique_ptr<Object>>> m_owned;
    std::vector<uint32_t>                                     m_free_ids;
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

namespace kamiwayland {

// Display::roundtrip waits for wl_callback.done.
struct SyncCallback final : Object {
    static constexpr std::string_view interface_name = "wl_callback";
    static constexpr uint32_t         interface_version = 1;
    bool                              done = false;
    TraceMessage                      trace_message(bool outgoing, uint16_t opcode) const noexcept override {
        return !outgoing && opcode == 0 ? TraceMessage{"done", "u"} : TraceMessage{};
    }
    SyncCallback(Display& d, uint32_t id, uint32_t ver) : Object(d, id, ver, interface_name) {}
    void dispatch(uint16_t opcode, std::span<const std::byte>) override {
        if (opcode == 0) {
            done = true;
            m_destroyed = true;
        }
    }
};

inline Object::Object(Display& d, uint32_t id, uint32_t version, std::string_view iface, std::span<const uint8_t> event_fd_counts)
    : m_display(d)
    , m_id(id)
    , m_version(version)
    , m_interface(iface)
    , m_event_fd_counts(event_fd_counts) {
    d.register_object(this);
}

inline Object::~Object() {
    m_display.unregister_object(*this, m_event_fd_counts);
}

inline void Object::retire() {
    m_destroyed = true;
    m_display.unregister_object(*this, m_event_fd_counts);
}

inline void Object::require_live() const {
    if (m_destroyed) {
        std::println(std::cerr, "kamiwayland: request used retired {}#{}", interface(), id());
        std::abort();
    }
}

inline bool Object::same_display(const Object* arg) const {
    if (!arg) return true;
    arg->require_live();
    if (&arg->m_display == &m_display) return true;
    if (!m_display.m_error)
        m_display.transport_failure(std::format("{} request used {} from a different display", interface(), arg->interface()));
    return false;
}

inline bool Object::valid_string(std::optional<std::string_view> text) const {
    if (!text || !text->contains('\0')) return true;
    if (!m_display.m_error) m_display.transport_failure(std::format("{} request contains a string with an embedded NUL", interface()));
    return false;
}

inline void Object::do_send(uint16_t opcode, const MsgBuf& buf) {
    require_live();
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

inline void Display::trace(bool outgoing, uint32_t id, uint16_t opcode, std::span<const std::byte> payload,
                           std::span<const int> fds) const {
    Object::TraceMessage message{};
    std::string_view     iface = "discarded";
    if (id == 1) {
        iface = "wl_display";
        static constexpr Object::TraceMessage requests[] = {{"sync", "n"}, {"get_registry", "n"}};
        static constexpr Object::TraceMessage events[] = {{"error", "ous"}, {"delete_id", "u"}};
        const auto                            table = outgoing ? std::span(requests) : std::span(events);
        if (opcode < table.size()) message = table[opcode];
    } else if (auto it = m_objects.find(id); it != m_objects.end()) {
        iface = it->second->interface();
        message = it->second->trace_message(outgoing, opcode);
    }

    auto        time = std::chrono::floor<std::chrono::microseconds>(std::chrono::system_clock::now());
    std::string line = std::format("[{:%T}] {}{}#{}.", time, outgoing ? " -> " : "", iface, id);
    if (message.name.empty()) {
        std::println(std::cerr, "{}[opcode {}] ({} bytes)", line, opcode, payload.size());
        return;
    }
    line += message.name;
    line += '(';
    wire::SpanReader reader(payload);
    auto             append = std::back_inserter(line);
    bool             first = true;
    for (char type : message.signature) {
        if (!std::exchange(first, false)) line += ", ";
        switch (type) {
            case 'u':
                std::format_to(append, "{}", wire::read<uint32_t>(reader));
                break;
            case 'i':
                std::format_to(append, "{}", wire::read<std::int32_t>(reader));
                break;
            case 'f':
                std::format_to(append, "{}", wire::read<Fixed>(reader).as_double());
                break;
            case 's': {
                auto value = wire::read<std::optional<std::string>>(reader);
                if (value)
                    std::format_to(append, "{:?}", *value);
                else
                    line += "nil";
                break;
            }
            case 'o':
            case 'n': {
                auto ref = wire::read<uint32_t>(reader);
                if (type == 'n') line += "new id ";
                if (ref == 0)
                    line += "nil";
                else if (ref == 1)
                    line += "wl_display#1";
                else if (auto it = m_objects.find(ref); it != m_objects.end())
                    std::format_to(append, "{}#{}", it->second->interface(), ref);
                else
                    std::format_to(append, "#{}", ref);
                break;
            }
            case 'a': {
                auto size = wire::read<uint32_t>(reader);
                std::format_to(append, "array[{}]", size);
                reader.skip(size);
                reader.skip((4u - (size & 3u)) & 3u);
                break;
            }
            case 'h':
                if (fds.empty())
                    reader.invalidate();
                else {
                    std::format_to(append, "fd {}", fds.front());
                    fds = fds.subspan(1);
                }
                break;
        }
        if (!reader.ok()) {
            line += " [invalid argument]";
            break;
        }
    }
    std::println(std::cerr, "{})", line);
}

inline void Display::handle_display_event(uint16_t opcode, std::span<const std::byte> payload) {
    wire::SpanReader s(payload);
    switch (opcode) {
        case 0: { // wl_display::error - connection is permanently broken
            auto             id = wire::read<uint32_t>(s);
            auto             code = wire::read<uint32_t>(s);
            auto             msg = wire::read<std::string>(s);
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
            uint32_t   id = wire::read<uint32_t>(s);
            const auto object = m_objects.find(id);
            if (!s.ok() || id < 2 || id >= server_id_start || (object == m_objects.end() && !m_zombies.contains(id))) {
                m_error = std::format("invalid wl_display.delete_id: {}", id);
                break;
            }
            if (object != m_objects.end()) {
                object->second->m_destroyed = true;
                m_objects.erase(object);
            }
            m_zombies.erase(id);
            forget_owned_by(id);
            m_free_ids.push_back(id);
            break;
        }
    }
}

} // namespace kamiwayland
export namespace std::ranges {
template<class T> inline constexpr bool enable_borrowed_range<kamiwayland::Array::View<T>> = true;
}
