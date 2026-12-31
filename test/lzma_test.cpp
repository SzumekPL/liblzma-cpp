#undef NDEBUG // keep asserts in Release builds
#include <lzma.hpp>

#include <algorithm>
#include <cassert>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>
#ifdef _MSC_VER
#include <crtdbg.h>
#include <cstdlib>
#endif

// The wrapper must behave exactly like the C API, above all on bad input. liblzma does not use
// errno, so the lzma_ret code (and the bytes read and written) is all there is to compare: every
// error must carry the C code in lzma::category(), with that code's message.
// Deliberate differences (fixes):
//  1. A stream with an integrity check this liblzma does not know: C decodes it unverified and says
//     nothing unless LZMA_TELL_UNSUPPORTED_CHECK is set. The wrapper always sets it, and the code is
//     an error, not a warning: C can go on after it, a Decompressor then gives LZMA_PROG_ERROR.
//  2. All streams are read unless asked otherwise; C stops after the first unless LZMA_CONCATENATED
//     is set.
//  3. A moved-from object gives LZMA_PROG_ERROR, as C does for a stream after lzma_end; lzma_code(NULL)
//     would crash.
//  4. The action and the check are enums, so values C rejects need a cast; cast ones still behave as
//     in C. LZMA_FULL_BARRIER is left out: without threads it is the same as LZMA_FULL_FLUSH.

// The enums have the C values; the comparisons below pass the same value to both sides.
static_assert(int(lzma::Action::Run) == LZMA_RUN && int(lzma::Action::SyncFlush) == LZMA_SYNC_FLUSH &&
              int(lzma::Action::FullFlush) == LZMA_FULL_FLUSH && int(lzma::Action::Finish) == LZMA_FINISH);
static_assert(int(lzma::Check::None) == LZMA_CHECK_NONE && int(lzma::Check::Crc32) == LZMA_CHECK_CRC32 &&
              int(lzma::Check::Crc64) == LZMA_CHECK_CRC64 && int(lzma::Check::Sha256) == LZMA_CHECK_SHA256);

namespace {

using Bytes = lzma::Bytes;
using In = lzma::span<const std::uint8_t>;

int compared = 0, errors = 0;
constexpr std::uint8_t kFill = 0xEE; // output buffers start with this, one guard byte past the room
constexpr std::uint32_t kFlags = LZMA_CONCATENATED | LZMA_TELL_UNSUPPORTED_CHECK; // what decompress() uses

Bytes bytes(std::string_view s) { return Bytes(s.begin(), s.end()); }

Bytes cat(std::initializer_list<Bytes> parts)
{
    Bytes all;
    for (const Bytes& p : parts)
        all.insert(all.end(), p.begin(), p.end());
    return all;
}

Bytes head(const Bytes& b, std::size_t n) { return Bytes(b.begin(), b.begin() + static_cast<std::ptrdiff_t>(n)); }

// Bytes 0..range-1; a small range compresses well, 256 not at all.
Bytes pseudoRandom(std::size_t n, std::uint32_t seed, std::uint32_t range = 256)
{
    Bytes v(n);
    for (auto& b : v) {
        seed = seed * 1664525u + 1013904223u;
        b = static_cast<std::uint8_t>((seed >> 24) % range);
    }
    return v;
}

// The wrapper's error is exactly the C return code, in the liblzma category, with its message.
bool is(const lzma::Error& e, lzma_ret raw)
{
    return e.code == std::error_code(static_cast<int>(raw), lzma::category()) && e.message == e.code.message();
}

// --- One-shot ---------------------------------------------------------------------------------------

lzma_ret cCompress(const Bytes& src, std::uint32_t preset, int check, Bytes& out)
{
    out.assign(lzma_stream_buffer_bound(src.size()), kFill);
    std::size_t n = 0;
    const lzma_ret r = lzma_easy_buffer_encode(preset, static_cast<lzma_check>(check), nullptr, src.data(),
                                               src.size(), out.data(), &n, out.size());
    out.resize(n);
    return r;
}

Bytes compressed(const Bytes& src, std::uint32_t preset = 0, int check = LZMA_CHECK_CRC64)
{
    Bytes out;
    const lzma_ret r = cCompress(src, preset, check, out);
    assert(r == LZMA_OK);
    return out;
}

void sameCompress(const Bytes& src, std::uint32_t preset, int check)
{
    ++compared;
    Bytes want;
    const lzma_ret raw = cCompress(src, preset, check, want);
    const auto ours = lzma::compress(src, preset, static_cast<lzma::Check>(check));
    if (raw != LZMA_OK) {
        ++errors;
        assert(!ours && is(ours.error(), raw));
        return;
    }
    assert(ours && *ours == want);
}

// memLimit is what C needs after LZMA_MEMLIMIT_ERROR.
lzma_ret cDecompress(const Bytes& src, std::size_t maxSize, std::uint64_t& memLimit, Bytes& out,
                     std::uint32_t flags = kFlags)
{
    out.assign(maxSize, kFill);
    std::size_t in = 0, n = 0;
    const lzma_ret r = lzma_stream_buffer_decode(&memLimit, flags, nullptr, src.data(), &in, src.size(),
                                                 out.data(), &n, out.size());
    out.resize(n);
    return r;
}

lzma_ret sameDecompress(const Bytes& src, std::size_t maxSize, std::uint64_t memLimit = lzma::defaultMemLimit)
{
    ++compared;
    Bytes want;
    std::uint64_t limit = memLimit;
    const lzma_ret raw = cDecompress(src, maxSize, limit, want);
    const auto ours = lzma::decompress(src, maxSize, memLimit);
    if (raw != LZMA_OK) {
        ++errors;
        assert(!ours && is(ours.error(), raw));
    } else {
        assert(ours && *ours == want);
    }
    return raw;
}

// --- Streaming --------------------------------------------------------------------------------------

// What one streaming call did on the C side.
struct Did {
    lzma_ret code;
    std::size_t read, written;
};

// A raw lzma_stream and a wrapper object side by side.
template <class Ours>
struct Pair {
    lzma_stream raw = LZMA_STREAM_INIT;
    lzma::Result<Ours> ours;

    template <class Init, class... Args>
    explicit Pair(Init init, Args... args) : ours(Ours::create(args...))
    {
        ++compared;
        const lzma_ret r = init(&raw);
        if (r != LZMA_OK) {
            ++errors;
            assert(!ours && is(ours.error(), r));
        } else {
            assert(ours);
        }
    }
    Pair(const Pair&) = delete;
    Pair& operator=(const Pair&) = delete;
    ~Pair() { lzma_end(&raw); }

    // The same call on both: same code, counts and bytes. Appends the bytes written to out.
    Did call(In in, std::size_t room, lzma::Action action, Bytes& out)
    {
        ++compared;
        Bytes a(room + 1, kFill), b(room + 1, kFill);
        raw.next_in = in.data();
        raw.avail_in = in.size();
        raw.next_out = a.data();
        raw.avail_out = room;
        const lzma_ret r = lzma_code(&raw, static_cast<lzma_action>(action));
        const auto o = step(*ours, in, lzma::span<std::uint8_t>(b.data(), room), action);
        assert(a == b && a.back() == kFill);
        const Did d{r, in.size() - raw.avail_in, room - raw.avail_out};
        if (r != LZMA_OK && r != LZMA_STREAM_END) {
            ++errors;
            assert(!o && is(o.error(), r));
            return d;
        }
        assert(o && o->done == (r == LZMA_STREAM_END) && o->read == d.read && o->written == d.written);
        out.insert(out.end(), a.begin(), a.begin() + static_cast<std::ptrdiff_t>(d.written));
        return d;
    }

private:
    static lzma::Result<lzma::Step> step(lzma::Compressor& c, In in, lzma::span<std::uint8_t> out, lzma::Action a)
    {
        return c.compress(in, out, a);
    }
    static lzma::Result<lzma::Step> step(lzma::Decompressor& d, In in, lzma::span<std::uint8_t> out, lzma::Action a)
    {
        return d.decompress(in, out, a);
    }
};

struct CompressPair : Pair<lzma::Compressor> {
    explicit CompressPair(std::uint32_t preset, int check = LZMA_CHECK_CRC64)
        : Pair([=](lzma_stream* s) { return lzma_easy_encoder(s, preset, static_cast<lzma_check>(check)); }, preset,
               static_cast<lzma::Check>(check))
    {
    }
};

struct DecompressPair : Pair<lzma::Decompressor> {
    explicit DecompressPair(bool concatenated = true, std::uint64_t memLimit = lzma::defaultMemLimit)
        : Pair(
              [=](lzma_stream* s) {
                  return lzma_stream_decoder(s, memLimit, concatenated ? kFlags : LZMA_TELL_UNSUPPORTED_CHECK);
              },
              memLimit, concatenated)
    {
    }
};

// Streaming compression side by side: `src` in pieces of inStep bytes, `room` bytes of output per
// call, each piece ended with `flush` (Run: no flush), then Finish. Returns the output.
Bytes sameStreamCompress(const Bytes& src, std::uint32_t preset, int check, std::size_t inStep, std::size_t room,
                         lzma::Action flush = lzma::Action::Run)
{
    CompressPair p(preset, check);
    Bytes out;
    if (!p.ours)
        return out;
    for (In all(src); !all.empty();) {
        In piece = all.first(std::min(inStep, all.size()));
        all = all.subspan(piece.size());
        for (Did d{}; flush == lzma::Action::Run ? !piece.empty() : d.code != LZMA_STREAM_END;) {
            d = p.call(piece, room, flush, out);
            assert(d.code == LZMA_OK || d.code == LZMA_STREAM_END);
            piece = piece.subspan(d.read);
        }
    }
    for (Did d{}; d.code != LZMA_STREAM_END;) {
        d = p.call({}, room, lzma::Action::Finish, out);
        assert(d.code == LZMA_OK || d.code == LZMA_STREAM_END);
    }
    return out;
}

// Streaming decompression side by side, Run for each piece and Finish once the input is used up.
// Stops at the end or the first error, then makes one more call. Returns the C code it stopped at.
lzma_ret sameStreamDecompress(const Bytes& src, bool concatenated, std::size_t inStep, std::size_t room, Bytes& out,
                              std::uint64_t memLimit = lzma::defaultMemLimit)
{
    DecompressPair p(concatenated, memLimit);
    In rest(src);
    for (;;) {
        const auto action = rest.empty() ? lzma::Action::Finish : lzma::Action::Run;
        const In in = rest.first(std::min(inStep, rest.size()));
        const Did d = p.call(in, room, action, out);
        rest = rest.subspan(d.read);
        if (d.code == LZMA_OK)
            continue;
        if (d.code == LZMA_UNSUPPORTED_CHECK) { // fix 1
            Bytes none(room);
            assert(is(p.ours->decompress(rest, none, action).error(), LZMA_PROG_ERROR));
            return d.code;
        }
        const Did after = p.call(in.subspan(d.read), room, action, out); // never any progress
        const bool again = d.code == LZMA_STREAM_END || d.code == LZMA_BUF_ERROR || d.code == LZMA_MEMLIMIT_ERROR;
        assert(after.code == (again ? d.code : LZMA_PROG_ERROR) && after.read == 0 && after.written == 0);
        return d.code;
    }
}

Bytes readFile(const std::filesystem::path& p)
{
    std::ifstream f(p, std::ios::binary);
    assert(f);
    return Bytes(std::istreambuf_iterator<char>(f), {});
}

// Text goes in and comes out without a cast; every kind of input gives the same stream.
void testText()
{
    using lzma::Input;
    const std::string text = "plain text, plain text";
    const Bytes data = bytes(text), packed = compressed(data);
    const char literal[] = "plain text, plain text"; // its NUL is not data
    for (const Input in : {Input(text), Input(std::string_view(text)), Input(literal), Input(data), Input(In(data))}) {
        assert(in.size() == text.size());
        assert(lzma::orThrow(lzma::compress(in, 0)) == packed);
    }
    assert(lzma::orThrow(lzma::compress("plain text, plain text", 0)) == packed);
    // Braces work as for a span parameter.
    assert(lzma::orThrow(lzma::compress({data.data(), data.size()}, 0)) == packed);
    assert(lzma::orThrow(lzma::compress({data.begin(), data.end()}, 0)) == packed);
    assert(lzma::orThrow(lzma::compress({}, 0)) == compressed({}));

    const std::string file(lzma::asText(packed)); // an .xz file read into a string
    assert(lzma::asText(lzma::orThrow(lzma::decompress(file, 100))) == text && lzma::asText(Bytes()).empty());

    auto c = lzma::orThrow(lzma::Compressor::create(0));
    auto d = lzma::orThrow(lzma::Decompressor::create());
    Bytes buf(200);
    const lzma::Step in = lzma::orThrow(c.compress(text, buf, lzma::Action::Finish));
    assert(in.done && in.read == text.size());
    const std::string streamed(lzma::asText(buf).substr(0, in.written));
    const lzma::Step out = lzma::orThrow(d.decompress(streamed, buf, lzma::Action::Finish));
    assert(out.done && out.read == streamed.size() && lzma::asText(buf).substr(0, out.written) == text);

    const std::string zeros("a\0b", 3); // a NUL inside is data
    assert(Input(zeros).size() == 3 && Input(std::string()).empty() && Input().empty());
    const struct {
        char text[3], after[2];
    } noNul = {{'a', 'b', 'c'}, {'d', '\0'}};
    assert(Input(noNul.text).size() == 3); // not read past its end
    assert(Input("a\0b").size() == 3 && Input("").empty()); // only the NUL at the end is not data
    static_assert(!std::is_constructible_v<Input, const char*> && !std::is_constructible_v<Input, char*>);
    static_assert(!std::is_constructible_v<Input, char (&)[8]> && std::is_constructible_v<Input, const char (&)[8]>);
    static_assert(!std::is_constructible_v<Input, std::vector<int>> && !std::is_constructible_v<Input, int>);
}

} // namespace

int main()
{
#ifdef _MSC_VER // a failed assert prints and exits instead of opening a dialog
    _set_error_mode(_OUT_TO_STDERR);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    _CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR);
    _CrtSetReportMode(_CRT_ERROR, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ERROR, _CRTDBG_FILE_STDERR);
#endif

    Bytes all256;
    for (int i = 0; i < 256; ++i)
        all256.push_back(static_cast<std::uint8_t>(i));
    const Bytes inputs[] = {
        {},                             // empty, data() may be NULL
        {0x00},                         // one byte
        bytes("hello"),                 //
        all256,                         //
        pseudoRandom(65536, 1),         // fills one uncompressed LZMA2 chunk
        pseudoRandom(65537, 2),         // one over: two chunks
        pseudoRandom(300000, 3, 7),     // compressible, more than level 0's 256 KiB dictionary
        Bytes((std::size_t{2} << 20) + 1, 'x'), // one over the biggest compressed LZMA2 chunk (2 MiB)
    };
    const int checks[] = {INT_MIN, -1, 0, 1, 2, 4, 10, 15, 16, INT_MAX}; // known: 0, 1, 4, 10; IDs end at 15
    const std::uint32_t badPresets[] = {10, 31, 32, LZMA_PRESET_EXTREME >> 1, lzma::extreme(10), UINT32_MAX};

    // --- One-shot compress ------------------------------------------------------------------------------
    for (const Bytes& src : inputs)
        for (int check : checks) {
            sameCompress(src, 0, check);
            if (src.size() < 100000)
                sameCompress(src, lzma::extreme(0), check);
            for (std::uint32_t preset : badPresets)
                sameCompress(src, preset, check); // both wrong: the preset wins, as in C
        }
    for (std::uint32_t level = 1; level <= 9; ++level) // up to 674 MiB of encoder memory: one input
        for (std::uint32_t preset : {level, lzma::extreme(level)})
            sameCompress(inputs[3], preset, LZMA_CHECK_CRC64);
    {
        // An impossible size: lzma_stream_buffer_bound gives 0, so C gets no output buffer and refuses
        // before it reads anything.
        std::size_t n = 0;
        assert(lzma_stream_buffer_bound(SIZE_MAX) == 0);
        const lzma_ret raw = lzma_easy_buffer_encode(0, LZMA_CHECK_CRC64, nullptr, all256.data(), SIZE_MAX, nullptr, &n, 0);
        assert(raw == LZMA_PROG_ERROR && is(lzma::compress(In(all256.data(), SIZE_MAX), 0).error(), raw));
    }

    // --- One-shot decompress: valid, cut, corrupt, foreign and multi-stream input ----------------------
    std::vector<Bytes> streams;
    for (const Bytes& src : inputs)
        for (int check : {0, 1, 4, 10})
            streams.push_back(compressed(src, 0, check));
    const Bytes text = bytes("hello hello hello hello, liblzma!");
    const Bytes z = compressed(text), empty = compressed({});
    const Bytes big = compressed(inputs[6]);
    const Bytes blocks = sameStreamCompress(inputs[6], 0, LZMA_CHECK_CRC32, 70000, 4096, lzma::Action::FullFlush); // 5 blocks
    streams.push_back(blocks);
    for (std::size_t n = 0; n < z.size(); ++n) // every cut
        streams.push_back(head(z, n));
    for (const Bytes* b : {&big, &blocks})
        for (std::size_t n : {b->size() / 2, b->size() - 13, b->size() - 1})
            streams.push_back(head(*b, n));
    for (std::size_t i = 0; i < z.size(); ++i) // every byte corrupted, two ways
        for (int mask : {0x01, 0xFF}) {
            Bytes c = z;
            c[i] = static_cast<std::uint8_t>(c[i] ^ mask);
            streams.push_back(std::move(c));
        }
    Bytes mid = big;
    mid[mid.size() / 2] ^= 0x10;
    streams.push_back(mid);
    streams.push_back(bytes("PK\x03\x04 not .xz data"));
    const Bytes one = {0}, two = {0, 0}, three = {0, 0, 0}, four = {0, 0, 0, 0}, eight(8, 0);
    for (const Bytes& pad : {one, two, three, four, cat({four, one}), eight}) { // multiples of 4 are fine
        streams.push_back(cat({z, pad}));
        streams.push_back(cat({z, pad, z}));
        streams.push_back(cat({pad, z})); // never before the first stream
        streams.push_back(pad);
    }
    streams.push_back(cat({z, z}));
    streams.push_back(cat({big, empty, four, compressed(all256, 1, LZMA_CHECK_SHA256), z}));
    streams.push_back(cat({empty, empty}));
    streams.push_back(cat({z, bytes("junk")}));                    // garbage shorter than a header
    streams.push_back(cat({z, bytes("junk longer than a header")}));
    streams.push_back(cat({z, head(z, 5)}));                       // a cut second stream
    streams.push_back(cat({z, head(z, z.size() / 2)}));
    streams.push_back(cat({z, mid}));                              // a corrupt second stream

    // The hand-made files of the xz test suite: good, bad and unsupported ones.
    int good = 0, bad = 0;
    std::vector<std::filesystem::path> files;
    for (const auto& f : std::filesystem::directory_iterator(XZ_TEST_FILES))
        files.push_back(f.path());
    std::sort(files.begin(), files.end()); // the same order everywhere
    for (const auto& f : files) {
        streams.push_back(readFile(f));
        const std::string name = f.filename().string();
        const lzma_ret r = sameDecompress(streams.back(), 1 << 20);
        if (f.extension() != ".xz") { // README, .lzma and .lz
            assert(r == LZMA_FORMAT_ERROR);
        } else if (name.compare(0, 5, "good-") == 0) {
            assert(r == LZMA_OK);
            ++good;
        } else {
            assert(r != LZMA_OK);
            ++bad;
        }
    }
    assert(good >= 20 && bad >= 45);
    const Bytes unknownCheck = readFile(std::filesystem::path(XZ_TEST_FILES) / "unsupported-check.xz");
    assert(sameDecompress(unknownCheck, 1000) == LZMA_UNSUPPORTED_CHECK);
    streams.push_back(cat({z, unknownCheck})); // only the second stream is a problem

    constexpr std::size_t kBig = std::size_t{3} << 20; // more than any output here
    std::vector<std::size_t> sizes;                    // output size of each stream, 33 (text) if it fails
    for (const Bytes& src : streams) {
        Bytes out;
        std::uint64_t limit = lzma::defaultMemLimit;
        sizes.push_back(cDecompress(src, kBig, limit, out) == LZMA_OK ? out.size() : text.size());
        const std::size_t size = sizes.back();
        for (std::size_t maxSize : {std::size_t{0}, std::size_t{1}, size - (size > 0), size, size + 1, size + 400000})
            sameDecompress(src, maxSize);
    }
    // Around the steps in which decompress() grows its buffer (64, 128, 256 KiB), whole and cut input.
    for (const Bytes& src : {big, blocks, head(big, big.size() - 1), head(blocks, blocks.size() / 2), mid})
        for (std::size_t step : {std::size_t{65536}, std::size_t{131072}, std::size_t{262144}})
            for (std::size_t maxSize : {step - 1, step, step + 1})
                sameDecompress(src, maxSize);

    // --- Memory limit -------------------------------------------------------------------------------------
    {
        std::uint64_t need = 1;
        Bytes out;
        assert(cDecompress(big, kBig, need, out) == LZMA_MEMLIMIT_ERROR && need > 256 * 1024);
        assert(sameDecompress(big, kBig, need) == LZMA_OK);
        for (std::uint64_t limit : {std::uint64_t{0}, std::uint64_t{1}, need - 1}) {
            assert(sameDecompress(big, kBig, limit) == LZMA_MEMLIMIT_ERROR);
            assert(sameDecompress(empty, kBig, limit) == LZMA_OK); // no block, no decoder
            assert(sameStreamDecompress(big, true, SIZE_MAX, 1000, out, limit) == LZMA_MEMLIMIT_ERROR);
        }
        // The default is enough for every preset ...
        for (std::uint32_t level = 0; level <= 9; ++level)
            assert(lzma_easy_decoder_memusage(level) <= lzma::defaultMemLimit &&
                   lzma_easy_decoder_memusage(lzma::extreme(level)) <= lzma::defaultMemLimit);
        // ... and stops a tiny file that asks for a 4 GiB dictionary. In a streamed .xz the first block
        // header is at 12 and its dictionary size at 16 (40: 4 GiB - 1, 41 and up: not valid).
        Bytes hostile = sameStreamCompress(text, 0, LZMA_CHECK_CRC32, SIZE_MAX, 1000);
        assert(hostile[12] == 2 && hostile[14] == 0x21 && hostile[15] == 1);
        for (int dict : {255, 41, 40}) {
            hostile[16] = static_cast<std::uint8_t>(dict);
            const std::uint32_t crc = lzma_crc32(hostile.data() + 12, 8, 0);
            for (int i = 0; i < 4; ++i)
                hostile[static_cast<std::size_t>(20 + i)] = static_cast<std::uint8_t>(crc >> (8 * i));
            assert(sameDecompress(hostile, 1000) == (dict == 40 ? LZMA_MEMLIMIT_ERROR : LZMA_OPTIONS_ERROR));
        }
        // Without a limit given (sameDecompress always gives one), one-shot and streaming.
        const auto oneShot = lzma::decompress(hostile, 1000);
        assert(!oneShot && is(oneShot.error(), LZMA_MEMLIMIT_ERROR));
        auto d = lzma::orThrow(lzma::Decompressor::create());
        const auto streamed = d.decompress(hostile, out, lzma::Action::Finish);
        assert(!streamed && is(streamed.error(), LZMA_MEMLIMIT_ERROR));
    }
    std::printf("one-shot same as C API: %d cases (%d errors), %d good and %d bad files of xz\n", compared, errors, good, bad);

    // --- Streaming: every input in pieces, small and large output room -----------------------------------
    using lzma::Action;
    for (const Bytes& src : inputs)
        for (std::size_t inStep : {std::size_t{1}, std::size_t{4093}, SIZE_MAX})
            for (std::size_t room : {std::size_t{1}, std::size_t{4093}, src.size() + 1000}) {
                if (src.size() > 1000 && (inStep == 1 || room == 1))
                    continue; // a call per byte: slow and adds nothing over the small inputs
                for (Action flush : {Action::Run, Action::SyncFlush, Action::FullFlush}) {
                    if (src.size() > 1'000'000 && (flush != Action::Run || (inStep == 4093 && room != 4093)))
                        continue; // the 2 MiB input: enough once
                    const Bytes out = sameStreamCompress(src, 0, LZMA_CHECK_CRC64, inStep, room, flush);
                    for (bool concatenated : {false, true}) {
                        Bytes back;
                        assert(sameStreamDecompress(out, concatenated, inStep, room, back) == LZMA_STREAM_END);
                        assert(back == src);
                    }
                }
            }
    for (int check : checks) { // bad parameters
        sameStreamCompress(text, lzma::extreme(1), check, SIZE_MAX, 100);
        for (std::uint32_t preset : badPresets)
            sameStreamCompress(text, preset, check, SIZE_MAX, 100);
    }
    for (std::size_t i = 0; i < streams.size(); ++i)
        for (bool concatenated : {false, true}) {
            Bytes out;
            sameStreamDecompress(streams[i], concatenated, SIZE_MAX, sizes[i] + 1, out);
            for (std::size_t inStep : {std::size_t{1}, std::size_t{7}})
                if (streams[i].size() < 1000 && sizes[i] < 1000)
                    sameStreamDecompress(streams[i], concatenated, inStep, 3, out);
        }

    // Misuse of a Compressor, side by side. Nothing here is final: the stream comes out right.
    {
        CompressPair p(0);
        Bytes out;
        auto call = [&](In in, std::size_t room, Action action) { return p.call(in, room, action, out).code; };
        const Bytes abc = bytes("abcdef");
        const In some(abc.data(), 2);
        assert(call({}, 100, Action::Run) == LZMA_OK); // writes the header
        assert(call({}, 100, Action::Run) == LZMA_OK); // the first call with nothing to do is LZMA_OK,
        assert(call({}, 100, Action::Run) == LZMA_BUF_ERROR); // the next ones are not
        assert(call({}, 100, Action::Run) == LZMA_BUF_ERROR);
        for (int action : {INT_MIN, -1, 5, INT_MAX}) // fix 4: only through a cast
            assert(call(abc, 100, static_cast<Action>(action)) == LZMA_PROG_ERROR);
        assert(call(abc, 100, Action::Run) == LZMA_OK);
        assert(call(abc, 1, Action::SyncFlush) == LZMA_OK);
        assert(call(some, 100, Action::SyncFlush) == LZMA_PROG_ERROR); // flush with different input
        assert(call({}, 100, Action::Run) == LZMA_PROG_ERROR);         // another action while flushing
        assert(call({}, 100, Action::FullFlush) == LZMA_PROG_ERROR);
        assert(call({}, 100, Action::Finish) == LZMA_PROG_ERROR);
        assert(call({}, 100, Action::SyncFlush) == LZMA_STREAM_END);
        auto sofar = lzma::Decompressor::create(); // all given so far can be read back now
        Bytes buf(100);
        auto s = sofar->decompress(out, buf, Action::Run);
        assert(s && !s->done && head(buf, s->written) == bytes("abcdefabcdef"));
        assert(call(some, 100, static_cast<Action>(LZMA_FULL_BARRIER)) == LZMA_STREAM_END); // as FullFlush
        assert(call(abc, 100, Action::FullFlush) == LZMA_STREAM_END);
        const Did d = p.call(abc, 1, Action::Finish, out);
        assert(d.code == LZMA_OK && d.read == 0 && d.written == 1); // no room even for the block header
        assert(call(some, 100, Action::Finish) == LZMA_PROG_ERROR);
        assert(call(abc, 100, Action::Run) == LZMA_PROG_ERROR);
        assert(call(abc, 100, Action::Finish) == LZMA_STREAM_END);
        const std::size_t size = out.size();
        for (Action action : {Action::Run, Action::SyncFlush, Action::Finish}) // after the end: done, does nothing
            assert(call(abc, 100, action) == LZMA_STREAM_END && out.size() == size);
        const auto back = lzma::decompress(out, 100);
        assert(back && *back == bytes("abcdefabcdefababcdefabcdef"));
    }

    // Misuse of a Decompressor: the flush actions do not exist for it, Finish fixes the input size.
    {
        DecompressPair p;
        Bytes out;
        for (Action action : {Action::SyncFlush, Action::FullFlush})
            assert(p.call(z, 100, action, out).code == LZMA_PROG_ERROR);
        const Did d = p.call(z, 1, Action::Finish, out);
        assert(d.code == LZMA_OK && d.written == 1);
        assert(p.call(In(z).first(3), 100, Action::Finish, out).code == LZMA_PROG_ERROR);
        const In rest = In(z).subspan(d.read);
        assert(p.call(rest, 100, Action::Run, out).code == LZMA_PROG_ERROR);
        assert(p.call(rest, 100, Action::Finish, out).code == LZMA_STREAM_END && out == text);
    }

    // Not enough input, then more: LZMA_BUF_ERROR is not final, and only Finish ends concatenated input.
    {
        DecompressPair p;
        Bytes out;
        assert(p.call(In(z).first(20), 100, Action::Run, out).code == LZMA_OK);
        assert(p.call({}, 100, Action::Run, out).code == LZMA_OK);
        assert(p.call({}, 100, Action::Run, out).code == LZMA_BUF_ERROR);
        assert(p.call(In(z).subspan(20), 100, Action::Run, out).code == LZMA_OK);
        assert(p.call(z, 100, Action::Run, out).code == LZMA_OK);
        assert(p.call({}, 100, Action::Finish, out).code == LZMA_STREAM_END && out == cat({text, text}));
    }

    // Moved-from objects act like a C stream after lzma_end (fix 3).
    {
        lzma_stream raw = LZMA_STREAM_INIT;
        assert(lzma_easy_encoder(&raw, 0, LZMA_CHECK_CRC64) == LZMA_OK);
        lzma_end(&raw);
        assert(lzma_code(&raw, LZMA_RUN) == LZMA_PROG_ERROR);
        auto c = lzma::Compressor::create(0);
        auto d = lzma::Decompressor::create();
        assert(c && d);
        lzma::Compressor c2 = std::move(*c);
        lzma::Decompressor d2 = std::move(*d);
        Bytes buf(100);
        assert(is(c->compress(z, buf, Action::Run).error(), LZMA_PROG_ERROR));
        assert(is(d->decompress(z, buf, Action::Run).error(), LZMA_PROG_ERROR));
        assert(c2.compress(z, buf, Action::Run) && d2.decompress(z, buf, Action::Run));
        *c = std::move(c2); // and back: an object that was moved from can be used again
        assert(c->compress(z, buf, Action::Run));
    }

    // One stream only: Step::read stops at its end; a new Decompressor reads the next one.
    {
        const Bytes twice = cat({z, z});
        Bytes buf(100);
        In rest(twice);
        for (int i = 0; i < 2; ++i) {
            auto d = lzma::Decompressor::create(lzma::defaultMemLimit, false);
            const auto s = d->decompress(rest, buf, Action::Run);
            assert(s && s->done && s->read == z.size() && s->written == text.size());
            rest = rest.subspan(s->read);
        }
    }
    std::printf("all same as C API: %d cases (%d errors)\n", compared, errors);

    // --- Fix 1: C without LZMA_TELL_UNSUPPORTED_CHECK decodes data nobody can verify ----------------------
    {
        Bytes out;
        std::uint64_t limit = UINT64_MAX;
        assert(cDecompress(unknownCheck, 1000, limit, out, 0) == LZMA_OK && !out.empty());
        assert(is(lzma::decompress(unknownCheck, 1000).error(), LZMA_UNSUPPORTED_CHECK));
        assert(sameStreamDecompress(unknownCheck, true, SIZE_MAX, 1000, out) == LZMA_UNSUPPORTED_CHECK);
    }

    // --- Fix 2: C without LZMA_CONCATENATED stops after the first stream -----------------------------------
    {
        const Bytes twice = cat({z, four, z});
        Bytes out;
        std::uint64_t limit = UINT64_MAX;
        assert(cDecompress(twice, 1000, limit, out, 0) == LZMA_OK && out == text);
        const auto d = lzma::decompress(twice, 1000);
        assert(d && *d == cat({text, text}));
    }

    // --- Wrapper basics ---------------------------------------------------------------------------------------
    const Bytes& src = inputs[6];
    const auto packed = lzma::compress(src);
    assert(packed && packed->size() < src.size());
    assert(lzma::decompress(*packed, src.size()).value() == src);
    assert(lzma::decompress(*packed, SIZE_MAX).value() == src);
    assert(is(lzma::decompress(*packed, src.size() - 1).error(), LZMA_BUF_ERROR));
    assert(is(lzma::decompress(In(*packed).first(packed->size() - 1), src.size()).error(), LZMA_DATA_ERROR));
    // The defaults: level 6 and CRC64, like the xz tool, one-shot and streaming. Extreme is a different, valid preset.
    assert(*packed == compressed(src, 6, LZMA_CHECK_CRC64));
    Bytes buf(src.size());
    const auto s = lzma::orThrow(lzma::Compressor::create()).compress(src, buf, Action::Finish);
    assert(s && s->done && head(buf, s->written) == sameStreamCompress(src, 6, LZMA_CHECK_CRC64, SIZE_MAX, src.size()));
    static_assert(lzma::extreme() == (6 | LZMA_PRESET_EXTREME) && lzma::extreme(9) == (9 | LZMA_PRESET_EXTREME));
    // A decompression bomb stops at maxSize: 2 MiB of one letter pack into a few hundred bytes.
    const Bytes bomb = compressed(inputs[7]);
    assert(bomb.size() < 1000 && is(lzma::decompress(bomb, 1 << 20).error(), LZMA_BUF_ERROR));

    testText();

    // --- Errors: lzma::errc, the "liblzma" category, orThrow -------------------------------------------------
    using lzma::errc;
    const std::pair<errc, lzma_ret> codes[] = {
        {errc::unsupported_check, LZMA_UNSUPPORTED_CHECK}, {errc::mem_error, LZMA_MEM_ERROR},
        {errc::memlimit_error, LZMA_MEMLIMIT_ERROR},       {errc::format_error, LZMA_FORMAT_ERROR},
        {errc::options_error, LZMA_OPTIONS_ERROR},         {errc::data_error, LZMA_DATA_ERROR},
        {errc::buf_error, LZMA_BUF_ERROR},                 {errc::prog_error, LZMA_PROG_ERROR},
    };
    for (const auto& [ours, c] : codes) {
        const std::error_code code = ours;
        assert(code == std::error_code(static_cast<int>(c), lzma::category()) && code.message() != "unknown liblzma error");
    }
    assert(std::error_code(LZMA_SEEK_NEEDED, lzma::category()).message() == "unknown liblzma error");
    const lzma::Error e = lzma::decompress(bytes("not .xz data"), 100).error();
    assert(e.code == errc::format_error && e.code.value() == LZMA_FORMAT_ERROR);
    assert(e.code.category().name() == std::string_view("liblzma") && e.message == "not .xz data");
    assert(lzma::orThrow(lzma::compress(text, 0)) == z);
    bool thrown = false;
    try {
        lzma::orThrow(lzma::decompress(bytes("not .xz data"), 100));
    } catch (const std::system_error& x) {
        thrown = x.code() == errc::format_error;
    }
    assert(thrown);
    std::printf("error: %s\n", e.message.c_str());

    std::puts("all tests passed");
}
