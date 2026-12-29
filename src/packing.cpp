// SPDX-License-Identifier: AGPL-3.0-only
#include <oss/packing.h>
#include <algorithm>
#include <atomic>
#ifdef OSS_HAVE_ZSTD
#include <zstd.h>
#endif
#ifdef OSS_HAVE_XZ
#include <lzma.h>
#endif

namespace oss {
namespace {
std::atomic<int> zstdLevel{3}, xzPreset{1};

#ifdef OSS_HAVE_ZSTD
bool zstdCompress(const uint8_t* in, size_t n, std::vector<uint8_t>& out)
{
    out.resize(ZSTD_compressBound(n));
    const size_t size = ZSTD_compress(out.data(), out.size(), in, n, zstdLevel);
    if (ZSTD_isError(size)) return false;
    out.resize(size);
    return true;
}

bool zstdDecompress(const uint8_t* in, size_t n, uint8_t* out, size_t outLen)
{
    // one frame that says it holds outLen bytes, and nothing after it
    if (ZSTD_getFrameContentSize(in, n) != outLen || ZSTD_findFrameCompressedSize(in, n) != n) return false;
    return ZSTD_decompress(out, outLen, in, n) == outLen;
}
#endif

#ifdef OSS_HAVE_XZ
bool xzCompress(const uint8_t* in, size_t n, std::vector<uint8_t>& out)
{
    out.resize(lzma_stream_buffer_bound(n));
    size_t at = 0;
    if (lzma_easy_buffer_encode(uint32_t(xzPreset.load()), LZMA_CHECK_CRC32, nullptr, in, n, out.data(), &at, out.size()) != LZMA_OK) return false;
    out.resize(at);
    return true;
}

bool xzDecompress(const uint8_t* in, size_t n, uint8_t* out, size_t outLen)
{
    uint64_t memoryLimit = 64 << 20;       // a stream can name a dictionary of gigabytes
    size_t inAt = 0, outAt = 0;
    return lzma_stream_buffer_decode(&memoryLimit, 0, nullptr, in, &inAt, n, out, &outAt, outLen) == LZMA_OK && inAt == n && outAt == outLen;
}
#endif
}

const Packing& systemPacking()
{
    static const Packing packing{{
#ifdef OSS_HAVE_ZSTD
        {WrapZstd, "zstd", zstdCompress, zstdDecompress},
#endif
#ifdef OSS_HAVE_XZ
        {WrapXz, "xz", xzCompress, xzDecompress},
#endif
    }};
    return packing;
}

void setPackingLevels(int zstd, int xz)
{
    zstdLevel = zstd;
    // preset 9 differs from 8 only in a dictionary far bigger than a block, which the decoder's memory limit refuses
    xzPreset = std::clamp(xz, 0, 8);
}

} // namespace oss
