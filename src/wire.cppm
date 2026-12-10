export module kamiwayland:wire;
import std;

using std::int32_t;
using std::uint32_t;

export namespace kamiwayland {

// Fixed-point 24.8

struct Fixed {
    int32_t raw;

    // Matches libwayland's wl_fixed_from_double/to_int: from_double rounds to the
    // nearest 1/256 rather than truncating, and as_int truncates toward zero via
    // division rather than an arithmetic shift (which would floor negative values).
    [[nodiscard]] static Fixed from_double(double d) noexcept { return {static_cast<int32_t>(std::round(d * 256.0))}; }
    [[nodiscard]] static Fixed from_int(int32_t i) noexcept { return {i * 256}; }
    [[nodiscard]] double       as_double() const noexcept { return raw / 256.0; }
    [[nodiscard]] int32_t      as_int() const noexcept { return raw / 256; }
};

// Out-of-band fd wrapper

struct Fd {
    int value;
};

// Message encoder
//
// Accumulates a request payload + fd list.
// operator<< dispatches at compile time per argument type.

class MsgBuf {
    std::vector<std::byte> m_data;
    std::vector<int>       m_fds;

    void append4(uint32_t v) {
        auto b = std::bit_cast<std::array<std::byte, 4>>(v);
        m_data.append_range(b);
    }

    void pad() { m_data.resize((m_data.size() + 3) & ~3u, std::byte{0}); }

public:
    MsgBuf& operator<<(uint32_t v) {
        append4(v);
        return *this;
    }
    MsgBuf& operator<<(int32_t v) {
        append4(std::bit_cast<uint32_t>(v));
        return *this;
    }
    MsgBuf& operator<<(Fixed f) {
        append4(std::bit_cast<uint32_t>(f.raw));
        return *this;
    }

    template<typename T>
        requires std::is_enum_v<T>
    MsgBuf& operator<<(T v) {
        return *this << std::to_underlying(v);
    }

    // The caller supplies NUL-free text. The encoder appends the terminator.
    MsgBuf& operator<<(std::string_view s) {
        auto len = static_cast<uint32_t>(s.size() + 1); // +1 for null terminator
        append4(len);
        m_data.append_range(std::as_bytes(std::span{s}));
        m_data.push_back(std::byte{0});
        pad();
        return *this;
    }

    // A nullable string argument. Wire null is length 0 with no content,
    // terminator, or padding - distinct from an empty string, which still
    // writes length 1 (just the terminator). std::string_view alone can't
    // represent that distinction.
    MsgBuf& operator<<(std::optional<std::string_view> s) {
        if (!s) {
            append4(0);
            return *this;
        }
        return *this << *s;
    }

    MsgBuf& operator<<(std::span<const std::byte> arr) {
        append4(static_cast<uint32_t>(arr.size()));
        m_data.insert(m_data.end(), arr.begin(), arr.end());
        pad();
        return *this;
    }

    MsgBuf& operator<<(Fd fd) {
        m_fds.push_back(fd.value);
        return *this;
    }

    [[nodiscard]] std::span<const std::byte> data() const noexcept { return m_data; }
    [[nodiscard]] std::span<const int>       fds() const noexcept { return m_fds; }
};

// Message decoder
//
// SpanReader is a lightweight cursor over an immutable byte span.
// Used by generated dispatch() methods to decode incoming event payloads.

namespace wire {

// Tracks whether every read so far stayed within the span. A message whose own
// declared sub-lengths (a string or array length prefix) don't actually fit in
// what's left is malformed - once that happens, m_ok latches false so nothing
// downstream mistakes a zero-filled or partial value for real data; the
// generated dispatch case checks ok() before invoking the user's callback.
class SpanReader {
    const std::byte* m_cur;
    const std::byte* m_end;
    bool             m_ok = true;

public:
    explicit SpanReader(std::span<const std::byte> s) noexcept : m_cur(s.data()), m_end(s.data() + s.size()) {}

    [[nodiscard]] bool        ok() const noexcept { return m_ok; }
    [[nodiscard]] std::size_t remaining() const noexcept { return static_cast<std::size_t>(m_end - m_cur); }
    void                      invalidate() noexcept { m_ok = false; }

    // Bounds-checks n against what's left, without reading anything - callers
    // allocating a buffer sized by a wire-supplied length must call this first,
    // so an oversized length fails here rather than driving an unbounded allocation.
    [[nodiscard]] bool try_reserve(std::size_t n) noexcept {
        if (!m_ok || n > remaining()) {
            m_ok = false;
            return false;
        }
        return true;
    }

    void read(char* dest, std::size_t n) noexcept {
        if (!try_reserve(n)) return;
        // memcpy requires non-null args even at n==0, but an empty
        // destination vector's data() is null under libc++.
        if (n) std::memcpy(dest, m_cur, n);
        m_cur += n;
    }

    void skip(std::size_t n) noexcept {
        if (!try_reserve(n)) return;
        m_cur += n;
    }
};

template<typename T> [[nodiscard]] T read(SpanReader&);

template<> [[nodiscard]] inline uint32_t read<uint32_t>(SpanReader& s) {
    std::array<char, 4> b{};
    s.read(b.data(), 4);
    return std::bit_cast<uint32_t>(b);
}

template<> [[nodiscard]] inline int32_t read<int32_t>(SpanReader& s) {
    return std::bit_cast<int32_t>(read<uint32_t>(s));
}

template<> [[nodiscard]] inline Fixed read<Fixed>(SpanReader& s) {
    return Fixed{std::bit_cast<int32_t>(read<uint32_t>(s))};
}

namespace detail {

// A wire string is a length (content + terminator), the content, a mandatory
// NUL, and padding to a 4-byte boundary; a length of 0 means null, with no
// content, terminator, or padding at all. Shared by the nullable and
// non-nullable readers below; nullopt covers both "was null" and "malformed"
// (truncated, or a payload that isn't NUL-terminated exactly once at the end -
// an embedded NUL earlier is a forbidden encoding, not a shorter string).
[[nodiscard]] inline std::optional<std::string> read_string_or_null(SpanReader& s) {
    uint32_t len = read<uint32_t>(s); // includes null terminator
    if (!s.ok() || len == 0) return std::nullopt;
    if (!s.try_reserve(len)) return std::nullopt;
    std::string str(len, '\0');
    s.read(str.data(), len);
    if (!s.ok() || str.find('\0') != len - 1) {
        s.invalidate();
        return std::nullopt;
    }
    str.resize(len - 1);             // strip the terminator
    s.skip(((len + 3) & ~3u) - len); // alignment padding
    return str;
}

} // namespace detail

template<> [[nodiscard]] inline std::string read<std::string>(SpanReader& s) {
    auto r = detail::read_string_or_null(s);
    if (!r) {
        // A wire null (length 0) on a field the protocol doesn't declare
        // allow-null="true" is itself a malformed message, not an empty
        // string - a genuinely malformed read already left s invalid.
        if (s.ok()) s.invalidate();
        return {};
    }
    return std::move(*r);
}

template<> [[nodiscard]] inline std::optional<std::string> read<std::optional<std::string>>(SpanReader& s) {
    return detail::read_string_or_null(s);
}

} // namespace wire
} // namespace kamiwayland