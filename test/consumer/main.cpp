#include <lzma.hpp>

int main()
{
    const lzma::Bytes data(1000, 'x');
    const auto packed = lzma::compress(data);
    if (!packed)
        return 1;
    const auto back = lzma::decompress(*packed, data.size());
    return back && *back == data ? 0 : 1;
}
