#pragma once
// C++17/C++23 RAII wrapper for liblzma 5.8.5 (XZ Utils), .xz format: one-shot compress/decompress to
// std::vector and streaming Compressor/Decompressor. Errors carry the library's LZMA_* code as
// std::error_code (lzma::errc).

#include <lzma.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

namespace lzma {

// Everything up to the C++17/C++23 switch below is shared by both variants: one category object, so
// error codes compare equal in a program that mixes both standards.

// The error values of lzma_ret, as std::error_code: e.code == lzma::errc::data_error.
enum class errc {
    unsupported_check = LZMA_UNSUPPORTED_CHECK,
    mem_error = LZMA_MEM_ERROR,
    memlimit_error = LZMA_MEMLIMIT_ERROR,
    format_error = LZMA_FORMAT_ERROR,
    options_error = LZMA_OPTIONS_ERROR,
    data_error = LZMA_DATA_ERROR,
    buf_error = LZMA_BUF_ERROR,
    prog_error = LZMA_PROG_ERROR,
};

} // namespace lzma

template <>
struct std::is_error_code_enum<lzma::errc> : std::true_type {};

namespace lzma {

// liblzma has no texts of its own, so they come from this table.
inline const std::error_category& category() noexcept
{
    struct Category : std::error_category {
        const char* name() const noexcept override { return "liblzma"; }
        std::string message(int c) const override
        {
            switch (c) {
            case LZMA_UNSUPPORTED_CHECK: return "unsupported integrity check, data cannot be verified";
            case LZMA_MEM_ERROR: return "out of memory";
            case LZMA_MEMLIMIT_ERROR: return "memory usage limit reached";
            case LZMA_FORMAT_ERROR: return "not .xz data";
            case LZMA_OPTIONS_ERROR: return "invalid or unsupported options";
            case LZMA_DATA_ERROR: return "compressed data is corrupt or cut short";
            case LZMA_BUF_ERROR: return "no progress possible: input ended or output is full";
            case LZMA_PROG_ERROR: return "invalid argument or call in the wrong order";
            default: return "unknown liblzma error";
            }
        }
    };
    static const Category c;
    return c;
}

inline std::error_code make_error_code(errc e) noexcept { return {static_cast<int>(e), category()}; }

struct Error {
    std::error_code code; // compare: e.code == lzma::errc::data_error
    std::string message;  // code.message(): liblzma gives no text of its own
};

using Bytes = std::vector<std::uint8_t>;

// Integrity check stored in the .xz stream (lzma_check). Crc64 is what the xz tool uses.
enum class Check {
    None = LZMA_CHECK_NONE,
    Crc32 = LZMA_CHECK_CRC32,
    Crc64 = LZMA_CHECK_CRC64,
    Sha256 = LZMA_CHECK_SHA256,
};

// What one streaming call does (lzma_action). A Decompressor takes only Run and Finish.
enum class Action {
    Run = LZMA_RUN,
    SyncFlush = LZMA_SYNC_FLUSH, // output so far can be decoded now
    FullFlush = LZMA_FULL_FLUSH, // the same, and ends the .xz block
    Finish = LZMA_FINISH,
};

// What one streaming call did.
struct Step {
    std::size_t read;    // bytes taken from the front of `in`
    std::size_t written; // bytes put at the front of `out`
    bool done;           // LZMA_STREAM_END: the flush or the whole stream is complete; false: LZMA_OK
};

// A preset level with the flag of `xz -e`: a lot slower, a little smaller. compress(src, extreme(9)).
constexpr std::uint32_t extreme(std::uint32_t level = LZMA_PRESET_DEFAULT) noexcept
{
    return level | LZMA_PRESET_EXTREME;
}

// Decoder memory allowed by default. Presets need up to 65 MiB (level 9), but a tiny hostile file
// can ask for 4 GiB.
inline constexpr std::uint64_t defaultMemLimit = std::uint64_t{128} << 20;

} // namespace lzma

// C++23: std::expected and std::span. Older: the header-only tl::expected and span-lite (which
// itself uses std::span in C++20), fetched by CMake and installed next to this header.
// Each variant opens its own inline namespace, so a program mixing C++17 and C++23 targets gets
// distinct symbols instead of one inline function name with two different return types.
#if __has_include(<version>)
#include <version>
#endif
#if defined(__cpp_lib_expected) && __cpp_lib_expected >= 202202L
#include <expected>
#include <span>
namespace lzma { inline namespace cxx23 {
using std::expected;
using std::span;
using std::unexpected;
#else
#include <nonstd/span.hpp>
#include <tl/expected.hpp>
namespace lzma { inline namespace cxx17 {
using nonstd::span;
using tl::expected;
using tl::unexpected;
#endif

template <class T>
using Result = expected<T, Error>;

// The exception API for every function: throws std::system_error(code, message).
template <class T>
T orThrow(Result<T> r)
{
    if (!r) {
        const Error& e = r.error();
        if (e.message == e.code.message())
            throw std::system_error(e.code); // what() would repeat the same text twice
        throw std::system_error(e.code, e.message);
    }
    if constexpr (!std::is_void_v<T>)
        return std::move(*r);
}

// What every function reads: a std::string, std::string_view or literal (without the NUL at its end), a std::vector, std::array
// or span of std::uint8_t. Does not own the bytes: like a std::string_view, it is for parameters.
class Input : public span<const std::uint8_t> {
    using Span = span<const std::uint8_t>;

public:
    using Span::Span; // {pointer, size} and {first, last}
    Input() = default;

    template <class T, std::enable_if_t<std::is_convertible_v<const T&, Span>, int> = 0>
    Input(const T& data) : Span(data)
    {
    }

    // Classes only. Not a char*: in f(p, n) the size n would be taken for the next parameter. Say
    // std::string_view(p, n).
    template <class T, std::enable_if_t<std::is_class_v<T> && !std::is_convertible_v<const T&, Span> &&
                                            std::is_convertible_v<const T&, std::string_view>, int> = 0>
    Input(const T& text) : Input(std::string_view(text), 0)
    {
    }

    // A literal or a constant array: all of it, but for one NUL at its end. A NUL inside is data.
    template <std::size_t N>
    Input(const char (&text)[N]) : Input(std::string_view(text, text[N - 1] == '\0' ? N - 1 : N))
    {
    }

    // A buffer, not text: say how much of it is data, std::string_view(buf, n).
    template <std::size_t N>
    Input(char (&)[N]) = delete;

private:
    Input(std::string_view s, int) : Span(reinterpret_cast<const std::uint8_t*>(s.data()), s.size()) {}
};

// Decompressed bytes as text, without a copy: std::string s(asText(bytes)). Valid as long as the bytes.
inline std::string_view asText(span<const std::uint8_t> bytes) noexcept
{
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

namespace detail {

inline unexpected<Error> fail(lzma_ret r)
{
    const std::error_code code(static_cast<int>(r), category());
    return unexpected<Error>(Error{code, code.message()});
}

struct End {
    void operator()(lzma_stream* s) const noexcept
    {
        lzma_end(s);
        delete s;
    }
};
using Stream = std::unique_ptr<lzma_stream, End>;

// One lzma_code call on the spans.
inline Result<Step> step(lzma_stream* s, span<const std::uint8_t> in, span<std::uint8_t> out, Action action)
{
    if (!s) // moved-from object: what C says for a stream after lzma_end
        return fail(LZMA_PROG_ERROR);
    s->next_in = in.data();
    s->avail_in = in.size();
    s->next_out = out.data();
    s->avail_out = out.size();
    const lzma_ret r = lzma_code(s, static_cast<lzma_action>(action));
    if (r != LZMA_OK && r != LZMA_STREAM_END)
        return fail(r);
    return Step{in.size() - s->avail_in, out.size() - s->avail_out, r == LZMA_STREAM_END};
}

} // namespace detail

// Streaming, both classes: call again with the part of `in` not yet read and more room in `out`.
// Errors, as in C:
// - LZMA_BUF_ERROR: the second call in a row that could neither read nor write. Not final: go on
//   with more input or room. With no more input to give, the data is cut short.
// - LZMA_PROG_ERROR for a bad or different action, or a changed `in` while flushing or finishing (it
//   must be exactly the unread rest). Not final: the right call still works.
// - Any other error is final: start over with a new object. What the failing call wrote is not counted.
// A moved-from object gives LZMA_PROG_ERROR.

// Streaming compressor to one .xz stream. Owns an lzma_stream (lzma_end on destruction); move-only.
class Compressor {
public:
    // preset: 0..9 or extreme(0..9). Level 6 takes about 94 MiB of memory, level 9 about 674 MiB.
    // Errors: LZMA_OPTIONS_ERROR (bad preset), LZMA_UNSUPPORTED_CHECK, LZMA_PROG_ERROR (not a check
    // ID at all), LZMA_MEM_ERROR.
    static Result<Compressor> create(std::uint32_t preset = LZMA_PRESET_DEFAULT, Check check = Check::Crc64)
    {
        detail::Stream s(new lzma_stream{}); // zeroed = LZMA_STREAM_INIT
        if (const lzma_ret r = lzma_easy_encoder(s.get(), preset, static_cast<lzma_check>(check)); r != LZMA_OK)
            return detail::fail(r);
        return Compressor(std::move(s));
    }

    // One lzma_code call. Run never gives done. SyncFlush and FullFlush: repeat until done, then go on
    // with Run or Finish. Finish: repeat until done; every call after that gives done and does nothing.
    Result<Step> compress(Input in, span<std::uint8_t> out, Action action)
    {
        return detail::step(s_.get(), in, out, action);
    }

private:
    explicit Compressor(detail::Stream s) noexcept : s_(std::move(s)) {}
    detail::Stream s_;
};

// Streaming .xz decompressor. Owns an lzma_stream (lzma_end on destruction); move-only.
class Decompressor {
public:
    // memLimit: most memory the decoder may take, in bytes; a stream that needs more is
    // LZMA_MEMLIMIT_ERROR.
    // concatenated: read all streams in a row and the zero padding between and after them, as `xz -d`
    // does. false: stop after the first stream; Step::read then ends exactly where the stream does.
    // Errors: LZMA_MEM_ERROR.
    static Result<Decompressor> create(std::uint64_t memLimit = defaultMemLimit, bool concatenated = true)
    {
        detail::Stream s(new lzma_stream{});
        // Fix: without TELL_UNSUPPORTED_CHECK, C decodes such a stream unverified and says nothing.
        const std::uint32_t flags = LZMA_TELL_UNSUPPORTED_CHECK | (concatenated ? LZMA_CONCATENATED : 0);
        if (const lzma_ret r = lzma_stream_decoder(s.get(), memLimit, flags); r != LZMA_OK)
            return detail::fail(r);
        return Decompressor(std::move(s));
    }

    // One lzma_code call: Run while more input may come, Finish with the last of it. When concatenated,
    // only Finish gives done (Run cannot know that no other stream follows).
    // Errors: LZMA_FORMAT_ERROR (not .xz), LZMA_DATA_ERROR (corrupt), LZMA_BUF_ERROR (cut short, see
    // above), LZMA_MEMLIMIT_ERROR, LZMA_UNSUPPORTED_CHECK, LZMA_OPTIONS_ERROR (needs features this
    // liblzma does not have), LZMA_MEM_ERROR.
    // The integrity check comes after the data it covers: do not trust the output before done. A stream
    // made with Check::None has nothing to check.
    Result<Step> decompress(Input in, span<std::uint8_t> out, Action action)
    {
        auto r = detail::step(s_.get(), in, out, action);
        if (!r && r.error().code == errc::unsupported_check)
            s_.reset(); // fix: C would go on and decode the data unverified
        return r;
    }

private:
    explicit Decompressor(detail::Stream s) noexcept : s_(std::move(s)) {}
    detail::Stream s_;
};

// Compresses all of src into one .xz stream (lzma_easy_buffer_encode).
// preset, check, errors: see Compressor::create. Like any std::vector, the output can throw
// std::bad_alloc.
inline Result<Bytes> compress(Input src, std::uint32_t preset = LZMA_PRESET_DEFAULT, Check check = Check::Crc64)
{
    Bytes out(lzma_stream_buffer_bound(src.size())); // 0 if src is impossibly big: LZMA_PROG_ERROR below
    std::size_t n = 0;
    const lzma_ret r = lzma_easy_buffer_encode(preset, static_cast<lzma_check>(check), nullptr, src.data(),
                                               src.size(), out.data(), &n, out.size());
    if (r != LZMA_OK)
        return detail::fail(r);
    out.resize(n);
    out.shrink_to_fit(); // the buffer was sized for the input; the output is usually far smaller
    return out;
}

// Decompresses everything in src, as `xz -d` does: all streams in a row and the zero padding (in
// multiples of 4 bytes) between and after them. Anything else after a stream is LZMA_DATA_ERROR.
// The same results as lzma_stream_buffer_decode with maxSize bytes of room, but memory grows with the
// output. maxSize caps it, and so the memory a decompression bomb can take (vector growth: up to about
// 3 x maxSize at the peak, plus memLimit).
// Errors: LZMA_BUF_ERROR (more than maxSize bytes), LZMA_DATA_ERROR (corrupt or cut short), and the
// rest as in Decompressor::decompress.
inline Result<Bytes> decompress(Input src, std::size_t maxSize, std::uint64_t memLimit = defaultMemLimit)
{
    auto d = Decompressor::create(memLimit);
    if (!d)
        return unexpected<Error>(d.error());
    Bytes out;
    for (;;) {
        const std::size_t old = out.size();
        out.resize(old + std::min<std::size_t>(std::max<std::size_t>(old, 64 * 1024), maxSize - old));
        const auto s = d->decompress(src, span<std::uint8_t>(out).subspan(old), Action::Finish);
        if (!s)
            return unexpected<Error>(s.error());
        out.resize(old + s->written);
        src = src.subspan(s->read);
        if (s->done)
            return out;
        if (src.empty()) // cut short, even if out is full: the last byte of a stream makes no output
            return detail::fail(LZMA_DATA_ERROR);
        if (out.size() == maxSize)
            return detail::fail(LZMA_BUF_ERROR);
    }
}

}} // namespace lzma::cxx23 or lzma::cxx17
