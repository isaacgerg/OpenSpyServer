// SPDX-License-Identifier: AGPL-3.0-only
#include <oss/packing.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <memory>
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
    // kept from block to block, one a thread
    thread_local const std::unique_ptr<ZSTD_CCtx, size_t (*)(ZSTD_CCtx*)> context(ZSTD_createCCtx(), ZSTD_freeCCtx);
    if (!context || ZSTD_isError(ZSTD_CCtx_setParameter(context.get(), ZSTD_c_compressionLevel, zstdLevel))
        || ZSTD_isError(ZSTD_CCtx_setParameter(context.get(), ZSTD_c_checksumFlag, 1))) return false;
    out.resize(ZSTD_compressBound(n));
    const size_t size = ZSTD_compress2(context.get(), out.data(), out.size(), in, n);
    if (ZSTD_isError(size)) return false;
    out.resize(size);
    return true;
}

bool zstdDecompress(const uint8_t* in, size_t n, uint8_t* out, size_t outLen)
{
    // one frame that says it holds outLen bytes and carries a checksum (ZSTD_decompress verifies it), and nothing after it
    if (n < 5 || std::memcmp(in, "\x28\xb5\x2f\xfd", 4) != 0 || !(in[4] & 0x04)) return false;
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
    // the stream's check is verified; one that liblzma cannot verify is refused, not passed over
    return lzma_stream_buffer_decode(&memoryLimit, LZMA_TELL_UNSUPPORTED_CHECK, nullptr, in, &inAt, n, out, &outAt, outLen) == LZMA_OK && inAt == n && outAt == outLen;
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
    // the encoder's memory is allocated for every block: about 100 MB at preset 6 and four times that at 8. A block for
    // which it can't be had goes out unwrapped, and a preset's bigger dictionary is of no use to something block sized.
    xzPreset = std::clamp(xz, 0, 6);
}

} // namespace oss
