<p align="center">
  <img width="592" src="docs/logo.svg" alt="liblzma-cpp: xz compression for modern C++">
</p>

<p align="center">
  <img src="https://img.shields.io/badge/C%2B%2B-17%20%7C%2023-4f46e5?style=flat-square" alt="C++17 and C++23">
  <img src="https://img.shields.io/badge/liblzma-5.8.5-2dd4bf?style=flat-square" alt="liblzma 5.8.5">
  <img src="https://img.shields.io/badge/wrapper-one%20header-0ea5e9?style=flat-square" alt="the wrapper is one header">
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-MIT-3fb950?style=flat-square" alt="MIT license"></a>
</p>

<p align="center">
  <a href="#-quick-start">Quick start</a> ·
  <a href="#-api">API</a> ·
  <a href="#-errors">Errors</a> ·
  <a href="#-differences-from-the-c-api">Differences from C</a>
</p>

<h1></h1>

<img align="right" width="50%" src="docs/typed.svg" alt="The same job: 24 lines in C, 3 with liblzma-cpp">

**The liblzma you know, without the pain of C.**

A small C++17/C++23 wrapper for [liblzma](https://tukaani.org/xz/) 5.8.5 (XZ Utils), the C library that compresses data with the LZMA2 algorithm to the `.xz` format.

- **Easy:** one line to pack, one line to unpack.
- **Safe:** `lzma_stream` closes itself, and limits protect you from zip bombs.
- **Clear:** errors are values (`std::expected`), or exceptions with `lzma::orThrow`.
- **Small:** one header, C++17 or C++23.
- **Tested:** 250800 comparisons with the C library.

<br clear="right">

## 🚀 Quick start

### Step 1. Add it to your project

<details>
<summary><b>As a subfolder</b></summary>
<br>

```cmake
add_subdirectory(liblzma-cpp)
target_link_libraries(my_app PRIVATE lzma_cpp::lzma_cpp)
```

</details>

<details>
<summary><b>As an installed package</b></summary>
<br>

First `cmake --install build --prefix <folder>`, then:

```cmake
find_package(lzma_cpp CONFIG REQUIRED) # with -DCMAKE_PREFIX_PATH=<folder>
target_link_libraries(my_app PRIVATE lzma_cpp::lzma_cpp)
```

The install puts `lzma.h`, `liblzma` and the two C++17 headers in `lzma_cpp` subfolders, so it does not overwrite the files of a system liblzma.

</details>

### Step 2. Use it

```cpp
#include <lzma.hpp>
#include <iostream>
#include <string>

int main()
{
    const std::string text(10000, 'x');

    auto packed = lzma::compress(text); // level 6 and CRC64, like the xz tool
    if (!packed) {
        std::cerr << "compress: " << packed.error().message << '\n';
        return 1;
    }
    auto back = lzma::decompress(*packed, 1 << 20); // at most 1 MiB of output: protects from a zip bomb
    if (!back) {
        std::cerr << "decompress: " << back.error().message << '\n';
        return 1;
    }
    std::cout << text.size() << " -> " << packed->size() << " bytes, after unpacking "
              << (lzma::asText(*back) == text ? "the same" : "different") << '\n';
}
```

In parts, when the data is not all in memory, here with exceptions (`lzma::orThrow` throws `std::system_error`):

```cpp
auto c = lzma::orThrow(lzma::Compressor::create()); // level 6, CRC64
std::vector<std::uint8_t> out, buf(64 * 1024);
for (lzma::Input rest = text;;) {
    const auto action = rest.empty() ? lzma::Action::Finish : lzma::Action::Run;
    const lzma::Step s = lzma::orThrow(c.compress(rest, buf, action));
    out.insert(out.end(), buf.begin(), buf.begin() + s.written);
    rest = rest.subspan(s.read);
    if (s.done)
        break;
}

auto d = lzma::orThrow(lzma::Decompressor::create()); // all streams, up to 128 MiB of memory
std::vector<std::uint8_t> back;
for (lzma::Input rest = out;;) {
    const auto action = rest.empty() ? lzma::Action::Finish : lzma::Action::Run;
    const lzma::Step s = lzma::orThrow(d.decompress(rest, buf, action)); // cut data: buf_error
    back.insert(back.end(), buf.begin(), buf.begin() + s.written);
    rest = rest.subspan(s.read);
    if (s.done)
        break;
}
```

## 📖 API

| Call | What it does |
|---|---|
| `lzma::compress(src, preset = 6, check = Check::Crc64)` | Compresses all of `src` into one `.xz` stream (`lzma_easy_buffer_encode`) and returns `lzma::Bytes`. |
| `lzma::decompress(src, maxSize, memLimit = defaultMemLimit)` | Unpacks all streams from `src`, one after another, like `xz -d`, and returns `lzma::Bytes`. A result longer than `maxSize` is the error `buf_error`. |
| `lzma::Compressor::create(preset = 6, check = Check::Crc64)` | Creates a compressor for data in parts (`lzma_easy_encoder`). |
| `Compressor::compress(in, out, action)` | One call of `lzma_code`. |
| `lzma::Decompressor::create(memLimit = defaultMemLimit, concatenated = true)` | Creates a decompressor (`lzma_stream_decoder`). `concatenated = false`: only the first stream, `Step::read` stops exactly at its end. |
| `Decompressor::decompress(in, out, action)` | One call of `lzma_code`; `action` is `Run` or `Finish`. |
| `lzma::extreme(level = 6)` | A level with the "extreme" flag (`xz -e`), e.g. `lzma::compress(src, lzma::extreme(9))`: much slower, a little smaller result. |
| `lzma::Check` | The checksum in the stream: `None`, `Crc32`, `Crc64`, `Sha256`. |
| `lzma::Action` | `Run`, `SyncFlush`, `FullFlush`, `Finish` (in C `LZMA_RUN`, `LZMA_SYNC_FLUSH`, `LZMA_FULL_FLUSH`, `LZMA_FINISH`). |
| `lzma::Step` | The result of one call with a part of the data: `read` (how many bytes were taken from the start of `in`), `written` (how many were written at the start of `out`), `done` (`LZMA_STREAM_END`: ready; `false` is `LZMA_OK`). |
| `lzma::defaultMemLimit` | 128 MiB, the default memory limit of the decompressor. |
| `lzma::Bytes` | `std::vector<std::uint8_t>` |
| `lzma::Result<T>` | `lzma::expected<T, lzma::Error>` |
| `lzma::expected`, `lzma::span` | `std::expected` and `std::span` when the standard library has them (C++23, C++20); in C++17 `tl::expected` and `nonstd::span` (span-lite) with almost the same interface. |
| `lzma::orThrow(result)` | Returns the value or throws `std::system_error` with the same code. |

<details>
<summary><b>Good to know: levels, memory limits, streams</b></summary>
<br>

- `src` and `in` can be any `std::string`, `std::string_view`, string literal, or a `std::vector`, `std::array` or `span` of bytes, without a cast, and `out` is a `lzma::span<std::uint8_t>`. `lzma::asText(bytes)` shows the result as text (`std::string_view`).
- `preset` is 0–9 or `extreme(0–9)`. The compressor takes about 94 MiB of memory at level 6 and 674 MiB at 9, the decompressor at most 65 MiB for each of them.
- `decompress` reads streams one after another, and zeros between and after them (stream padding, a multiple of 4 bytes). Anything else after a stream is `data_error`, as in `xz -d`.
- `maxSize` also limits the memory: a zip bomb ends with the error `buf_error`. Because the vector grows, the memory at the peak is up to about 3 × `maxSize`, plus `memLimit`.
- `memLimit` limits the memory of the decompressor itself. The header of a file with only a few dozen bytes can ask for a dictionary of 4 GiB. A file made with its own, bigger dictionary gives `memlimit_error`: then give a bigger limit (`UINT64_MAX` turns it off).
- `Compressor` and `Decompressor` free the stream themselves (`lzma_end`). You can move them, but you cannot copy them. An object after a move returns `prog_error`, like C after `lzma_end`.
- Repeat a call with the rest of `in` (`in.subspan(step.read)`). Repeat `Finish`, `SyncFlush` and `FullFlush` with the same action and exactly this rest until `done` is `true`. After `SyncFlush` and `FullFlush` you can give more data, and `FullFlush` also ends the `.xz` block. After `Finish`, later calls give `done` and do nothing.
- The checksum comes after the data that it checks, so when you work in parts, do not trust the result until `done` is `true`. A file made with `Check::None` has nothing to check and is accepted, as in `xz -d`.
- A decompressor with `concatenated = true` ends (`done`) only with `Finish`, because with `Run` it does not know if another stream will come.

</details>

## 🚨 Errors

`result.error()` is `lzma::Error { std::error_code code; std::string message; }`. `code` has the value of `lzma_ret` from C and the category `lzma::category()` with the name `"liblzma"`. Compare it with `lzma::errc`: `e.code == lzma::errc::data_error`. `message` is `code.message()`, because liblzma has no texts of its own. `lzma::orThrow` throws `std::system_error(code)`.

| `lzma::errc` | C code | When |
|---|---|---|
| `format_error` | `LZMA_FORMAT_ERROR` | this is not `.xz` data |
| `data_error` | `LZMA_DATA_ERROR` | the data is damaged, or there is garbage after a stream; in `decompress` also a cut `src` |
| `buf_error` | `LZMA_BUF_ERROR` | the result of `decompress` is longer than `maxSize`; in parts: the second call in a row that did not read or write anything (e.g. the data was cut, or there is no space in `out`) |
| `memlimit_error` | `LZMA_MEMLIMIT_ERROR` | unpacking needs more memory than `memLimit` |
| `unsupported_check` | `LZMA_UNSUPPORTED_CHECK` | a checksum that liblzma does not know, so the data cannot be checked |
| `options_error` | `LZMA_OPTIONS_ERROR` | a wrong `preset`; the file uses filters or options that this liblzma does not support |
| `prog_error` | `LZMA_PROG_ERROR` | a wrong or changed action, another `in` during `Finish` or a flush; a call after a final error; an object after a move |
| `mem_error` | `LZMA_MEM_ERROR` | liblzma did not get memory |

When you work in parts, `buf_error`, and `prog_error` for a wrong call, are not final: give more data or space, or correct the call, and go on. After any other error create a new object.

## 🔍 Differences from the C API

The wrapper returns exactly the same as the C API. The test checks this mostly on bad data: in 250800 comparisons (7280 of them end with an error) it checks the error code against the code from C, the counters and every byte of the result. It uses wrong parameters, data cut in every place, every byte damaged, many streams with good and bad padding, `maxSize` and `memLimit` limits too small by one, wrong sequences of calls, and all files broken by hand from the tests of xz itself. `decompress` is compared with `lzma_stream_buffer_decode`. The differences are there on purpose:

<details>
<summary><b>Show all 4 differences</b></summary>
<br>

1. **An unknown checksum.** Without the flag `LZMA_TELL_UNSUPPORTED_CHECK`, C unpacks such a file without a check and says nothing about it. The wrapper always sets this flag, and the code is an error, not a warning: C lets you go on after it, `Decompressor` then returns only `prog_error`.
2. **Many streams.** Without the flag `LZMA_CONCATENATED`, C reads only the first stream. By default the wrapper reads all of them, like `xz -d`.
3. **An object after a move** returns `prog_error`; in C `lzma_code(NULL)` ends the program.
4. **`Action` and `Check` are enums**, so values that C rejects need a cast. There is no `LZMA_FULL_BARRIER`: without threads it works the same as `FullFlush`.

</details>

## 🔧 For developers

<details>
<summary><b>Build and test</b></summary>
<br>

You need CMake 3.24 or newer and a compiler with C++17 or newer. CMake downloads XZ Utils with FetchContent (git, the release tag from the first `GIT_TAG` in `CMakeLists.txt`) and builds only the static liblzma, without the `xz` tools, translations, documentation and threads. It also downloads two headers that replace missing types in C++17: [tl::expected](https://github.com/TartanLlama/expected) v1.3.1 and [span-lite](https://github.com/martinmoene/span-lite) v0.11.0. C++23 does not use them.

The releases 5.6.0 and 5.6.1 had a backdoor inside (CVE-2024-3094): never use them.

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
```

```powershell
cmake --build build --config Release
```

```powershell
ctest --test-dir build -C Release --output-on-failure
```

</details>

<details>
<summary><b>CI</b></summary>
<br>

- **CI** (`.github/workflows/ci.yml`) builds the project and runs the tests on every push to `main` and every PR: GCC and Clang on Ubuntu, MSVC on Windows, in Debug and Release (C++23), GCC in C++17, and GCC with ASan and UBSan (leaks, double free, access outside a buffer, undefined behavior). After the tests it installs the package and builds `test/consumer` with `find_package`, like another project would.
- **Upstream** (`.github/workflows/upstream.yml`) checks every Monday if there is a newer XZ Utils release tag. If yes, it updates the first `GIT_TAG`, builds, runs the tests and opens an issue `Upstream <tag>: tests passed/failed` with the result and a ready change for `CMakeLists.txt` (one issue for each release). You can also start it by hand (Actions → Upstream → Run workflow).

</details>

## 🚧 Limits

- Not supported: packing and unpacking in many threads, your own filter chains, the formats `.lzma`, `.lz` and raw LZMA, the index API (random access, `xz -l`) and your own allocators (`lzma_allocator`).
- liblzma is built without threads, so you cannot link the `lzma_*_mt` functions from `lzma.h`.
- When a call with a part of the data ends with an error other than `buf_error`, it is not known how much it wrote to `out`.
- `lzma::Bytes` is a normal `std::vector`: when there is no memory for the result, it throws `std::bad_alloc`.

## 📄 License

liblzma uses the 0BSD license (files `COPYING` and `COPYING.0BSD` in the XZ Utils source) and is linked statically here. The wrapper itself uses the MIT license (file `LICENSE`). The two C++17 headers installed with the package have their own licenses: tl::expected CC0, span-lite Boost Software License 1.0.

---

🤖 AI model used: Claude Opus 5.6 eXtra
