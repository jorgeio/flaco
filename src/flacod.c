/* flaco decoder. Copyright (c) 2026 Jorge Jimenez Ibarra. MIT licence: see LICENSE. */
/* FLAC decoding, from RFC 9639. Section numbers below are that document's.
 *
 * ---- Map of this file, in order (docs/SOURCE-MAP.md has more) ----
 *   compiler hints ........ FLACOD_CC: count-leading-zeros, COLD, SCALAR; none with FLACOD_PLAIN_C
 *   CRC-16 and MD5 ........ crc16_run, md5_frame: the frame and stream checks (FLACOD_CHECKS)
 *   bit reader ............ refill, fill, get, get_long, get_signed, unary, align: a cache of
 *                           FLACOD_CACHE_BITS bits over the input buffer (or the caller's memory)
 *   Rice codes ............ rice_run, residual: the residual of one partition at a time (9.2.7)
 *   prediction ............ fixed_restore, restore (lpc_restore32/64, LPC_LOOP): the samples back
 *                           from the residual (9.2.5, 9.2.6)
 *   residual + prediction . residual_pred, fused_*: both in one loop (FLACOD_FUSED, 64-bit cache)
 *   subframes ............. subframe: constant, verbatim, fixed, linear prediction (9.2)
 *   frames ................ header_at, frame, decorrelate (left/side, side/right, mid/side, 4.2)
 *   the stream ............ flacod_frame, flacod_mem, flacod_start
 *   metadata .............. flacod_open, flacod_open_mem: "fLaC", ID3v2 skipped, blocks (8)
 *   seeking ............... find_header, flacod_seek (FLACOD_SEEK)
 *
 * How damage is handled: the reader never reads outside the input; past the end it feeds zero
 * bytes and counts them (pad), and past_end() tells when bits from there were used. A frame
 * whose header, CRC-8, CRC-16 or contents do not add up is dropped with FLACOD_ERR_FRAME or
 * FLACOD_ERR_CRC; the next call goes on from the next sync code, so a damaged file loses only
 * its damaged frames. Every length and count read from the stream is checked against the
 * frame's and the caller's limits (room, the block size in STREAMINFO) before it is used.
 *
 * ---- Glossary ----
 *   cache, bits ... the bit cache and how many bits it holds; p, end: bytes not yet in it
 *   buf, buf_off .. the buffer the reader is in, and its offset in the input
 *   room .......... samples each channel's block[] holds (from flacod_mem's sizing)
 *   bps ........... bits per sample of a subframe (one more for a side channel, less wasted bits)
 *   crc_from, tail  how far the frame's CRC-16 has got; bytes of an earlier buffer not yet in it
 *   next, seek_to . the sample after the last frame returned; after a seek, the sample to land on
 *
 * Figures in the comments are the developer's own measurements, kept as the reason for a
 * choice, not guarantees. */
#include "flacod.h"
#include <string.h>

/* Standard C throughout. Where the compiler is GCC, clang or MSVC, its count-leading-zeros and a
 * few hints (inlining, branch weight, no vector code in the predictor) are used as well; define
 * FLACOD_PLAIN_C to build without any of them, as an unknown compiler would. */
#if defined(FLACOD_PLAIN_C)
#define FLACOD_CC 0
#elif defined(__clang__)
#define FLACOD_CC 2
#elif defined(__GNUC__)
#define FLACOD_CC 1
#elif defined(_MSC_VER)
#define FLACOD_CC 3
#else
#define FLACOD_CC 0
#endif

#if FLACOD_CC == 1
#define COLD __attribute__((noinline, cold))
/* The predictor loops read each sample just after writing it. Left alone, GCC turns the taps
 * into vector loads that span those writes, which the processor cannot forward from its store
 * buffer; the scalar loops are much faster. */
#define SCALAR __attribute__((optimize("no-tree-vectorize", "no-tree-slp-vectorize")))
#elif FLACOD_CC == 2
#define COLD __attribute__((noinline, cold))
#define SCALAR
#else
#define COLD
#define SCALAR
#endif

typedef flacod_cache_t bb_t;
#define BBW FLACOD_CACHE_BITS
#if BBW != 32 && BBW != 64
#error "FLACOD_CACHE_BITS must be 32 or 64"
#endif
#ifndef FLACOD_FUSED
#define FLACOD_FUSED (BBW == 64)
#endif
#if FLACOD_FUSED && BBW != 64
#error "FLACOD_FUSED needs the 64-bit cache"
#endif
#ifndef FLACOD_LPC_UNROLL
#define FLACOD_LPC_UNROLL 12
#endif
#ifndef FLACOD_CRC_SLICES
#define FLACOD_CRC_SLICES 8
#endif
#if FLACOD_READ_BUF < 64
#error "FLACOD_READ_BUF must be 64 or more"
#endif

#if FLACOD_CC == 1 || FLACOD_CC == 2
#define INLINE static inline __attribute__((always_inline))
#define UNLIKELY(x) __builtin_expect(!!(x), 0)
#define clz32(x) ((uint32_t)__builtin_clz(x))
#define clz64(x) ((uint32_t)__builtin_clzll(x))
#if FLACOD_CC == 2 || __GNUC__ >= 7
#define FALLTHROUGH __attribute__((fallthrough));
#else
#define FALLTHROUGH
#endif
#elif FLACOD_CC == 3
#include <intrin.h>
#define INLINE static __forceinline
#define UNLIKELY(x) (x)
#define FALLTHROUGH
static inline uint32_t clz32(uint32_t x)
{
    unsigned long i;
    _BitScanReverse(&i, x);
    return 31u - (uint32_t)i;
}
#if BBW == 64 && (defined(_M_X64) || defined(_M_ARM64))
static inline uint32_t clz64(uint64_t x)
{
    unsigned long i;
    _BitScanReverse64(&i, x);
    return 63u - (uint32_t)i;
}
#elif BBW == 64
static inline uint32_t clz64(uint64_t x)
{
    return x >> 32 ? clz32((uint32_t)(x >> 32)) : 32u + clz32((uint32_t)x);
}
#endif
#else
#define INLINE static inline
#define UNLIKELY(x) (x)
#define FALLTHROUGH
/* leading zero bits of a nonzero word */
static inline uint32_t clz32(uint32_t x)
{
    uint32_t n = 0;
    if (!(x >> 16)) {
        n += 16;
        x <<= 16;
    }
    if (!(x >> 24)) {
        n += 8;
        x <<= 8;
    }
    if (!(x >> 28)) {
        n += 4;
        x <<= 4;
    }
    if (!(x >> 30)) {
        n += 2;
        x <<= 2;
    }
    return n + !(x >> 31);
}
#if BBW == 64
static inline uint32_t clz64(uint64_t x)
{
    return x >> 32 ? clz32((uint32_t)(x >> 32)) : 32u + clz32((uint32_t)x);
}
#endif
#endif
#if BBW == 64
#define clzbb clz64
#else
#define clzbb clz32
#endif

/* ------------------------------------------------------------ CRC-16 (9.3) and MD5 (8.2) */
#if FLACOD_CHECKS
/* polynomial x^16 + x^15 + x^2 + 1. Row k: the CRC of one byte followed by k zero bytes, so eight
 * bytes go in one step. FLACOD_CRC_SLICES 1 keeps the first row only (the same result). */
static const uint16_t crc16_tab[FLACOD_CRC_SLICES][256] = {
    {
        0x0000, 0x8005, 0x800F, 0x000A, 0x801B, 0x001E, 0x0014, 0x8011, 0x8033, 0x0036, 0x003C,
        0x8039, 0x0028, 0x802D, 0x8027, 0x0022, 0x8063, 0x0066, 0x006C, 0x8069, 0x0078, 0x807D,
        0x8077, 0x0072, 0x0050, 0x8055, 0x805F, 0x005A, 0x804B, 0x004E, 0x0044, 0x8041, 0x80C3,
        0x00C6, 0x00CC, 0x80C9, 0x00D8, 0x80DD, 0x80D7, 0x00D2, 0x00F0, 0x80F5, 0x80FF, 0x00FA,
        0x80EB, 0x00EE, 0x00E4, 0x80E1, 0x00A0, 0x80A5, 0x80AF, 0x00AA, 0x80BB, 0x00BE, 0x00B4,
        0x80B1, 0x8093, 0x0096, 0x009C, 0x8099, 0x0088, 0x808D, 0x8087, 0x0082, 0x8183, 0x0186,
        0x018C, 0x8189, 0x0198, 0x819D, 0x8197, 0x0192, 0x01B0, 0x81B5, 0x81BF, 0x01BA, 0x81AB,
        0x01AE, 0x01A4, 0x81A1, 0x01E0, 0x81E5, 0x81EF, 0x01EA, 0x81FB, 0x01FE, 0x01F4, 0x81F1,
        0x81D3, 0x01D6, 0x01DC, 0x81D9, 0x01C8, 0x81CD, 0x81C7, 0x01C2, 0x0140, 0x8145, 0x814F,
        0x014A, 0x815B, 0x015E, 0x0154, 0x8151, 0x8173, 0x0176, 0x017C, 0x8179, 0x0168, 0x816D,
        0x8167, 0x0162, 0x8123, 0x0126, 0x012C, 0x8129, 0x0138, 0x813D, 0x8137, 0x0132, 0x0110,
        0x8115, 0x811F, 0x011A, 0x810B, 0x010E, 0x0104, 0x8101, 0x8303, 0x0306, 0x030C, 0x8309,
        0x0318, 0x831D, 0x8317, 0x0312, 0x0330, 0x8335, 0x833F, 0x033A, 0x832B, 0x032E, 0x0324,
        0x8321, 0x0360, 0x8365, 0x836F, 0x036A, 0x837B, 0x037E, 0x0374, 0x8371, 0x8353, 0x0356,
        0x035C, 0x8359, 0x0348, 0x834D, 0x8347, 0x0342, 0x03C0, 0x83C5, 0x83CF, 0x03CA, 0x83DB,
        0x03DE, 0x03D4, 0x83D1, 0x83F3, 0x03F6, 0x03FC, 0x83F9, 0x03E8, 0x83ED, 0x83E7, 0x03E2,
        0x83A3, 0x03A6, 0x03AC, 0x83A9, 0x03B8, 0x83BD, 0x83B7, 0x03B2, 0x0390, 0x8395, 0x839F,
        0x039A, 0x838B, 0x038E, 0x0384, 0x8381, 0x0280, 0x8285, 0x828F, 0x028A, 0x829B, 0x029E,
        0x0294, 0x8291, 0x82B3, 0x02B6, 0x02BC, 0x82B9, 0x02A8, 0x82AD, 0x82A7, 0x02A2, 0x82E3,
        0x02E6, 0x02EC, 0x82E9, 0x02F8, 0x82FD, 0x82F7, 0x02F2, 0x02D0, 0x82D5, 0x82DF, 0x02DA,
        0x82CB, 0x02CE, 0x02C4, 0x82C1, 0x8243, 0x0246, 0x024C, 0x8249, 0x0258, 0x825D, 0x8257,
        0x0252, 0x0270, 0x8275, 0x827F, 0x027A, 0x826B, 0x026E, 0x0264, 0x8261, 0x0220, 0x8225,
        0x822F, 0x022A, 0x823B, 0x023E, 0x0234, 0x8231, 0x8213, 0x0216, 0x021C, 0x8219, 0x0208,
        0x820D, 0x8207, 0x0202,
    },
#if FLACOD_CRC_SLICES == 8
    {
        0x0000, 0x8603, 0x8C03, 0x0A00, 0x9803, 0x1E00, 0x1400, 0x9203, 0xB003, 0x3600, 0x3C00,
        0xBA03, 0x2800, 0xAE03, 0xA403, 0x2200, 0xE003, 0x6600, 0x6C00, 0xEA03, 0x7800, 0xFE03,
        0xF403, 0x7200, 0x5000, 0xD603, 0xDC03, 0x5A00, 0xC803, 0x4E00, 0x4400, 0xC203, 0x4003,
        0xC600, 0xCC00, 0x4A03, 0xD800, 0x5E03, 0x5403, 0xD200, 0xF000, 0x7603, 0x7C03, 0xFA00,
        0x6803, 0xEE00, 0xE400, 0x6203, 0xA000, 0x2603, 0x2C03, 0xAA00, 0x3803, 0xBE00, 0xB400,
        0x3203, 0x1003, 0x9600, 0x9C00, 0x1A03, 0x8800, 0x0E03, 0x0403, 0x8200, 0x8006, 0x0605,
        0x0C05, 0x8A06, 0x1805, 0x9E06, 0x9406, 0x1205, 0x3005, 0xB606, 0xBC06, 0x3A05, 0xA806,
        0x2E05, 0x2405, 0xA206, 0x6005, 0xE606, 0xEC06, 0x6A05, 0xF806, 0x7E05, 0x7405, 0xF206,
        0xD006, 0x5605, 0x5C05, 0xDA06, 0x4805, 0xCE06, 0xC406, 0x4205, 0xC005, 0x4606, 0x4C06,
        0xCA05, 0x5806, 0xDE05, 0xD405, 0x5206, 0x7006, 0xF605, 0xFC05, 0x7A06, 0xE805, 0x6E06,
        0x6406, 0xE205, 0x2006, 0xA605, 0xAC05, 0x2A06, 0xB805, 0x3E06, 0x3406, 0xB205, 0x9005,
        0x1606, 0x1C06, 0x9A05, 0x0806, 0x8E05, 0x8405, 0x0206, 0x8009, 0x060A, 0x0C0A, 0x8A09,
        0x180A, 0x9E09, 0x9409, 0x120A, 0x300A, 0xB609, 0xBC09, 0x3A0A, 0xA809, 0x2E0A, 0x240A,
        0xA209, 0x600A, 0xE609, 0xEC09, 0x6A0A, 0xF809, 0x7E0A, 0x740A, 0xF209, 0xD009, 0x560A,
        0x5C0A, 0xDA09, 0x480A, 0xCE09, 0xC409, 0x420A, 0xC00A, 0x4609, 0x4C09, 0xCA0A, 0x5809,
        0xDE0A, 0xD40A, 0x5209, 0x7009, 0xF60A, 0xFC0A, 0x7A09, 0xE80A, 0x6E09, 0x6409, 0xE20A,
        0x2009, 0xA60A, 0xAC0A, 0x2A09, 0xB80A, 0x3E09, 0x3409, 0xB20A, 0x900A, 0x1609, 0x1C09,
        0x9A0A, 0x0809, 0x8E0A, 0x840A, 0x0209, 0x000F, 0x860C, 0x8C0C, 0x0A0F, 0x980C, 0x1E0F,
        0x140F, 0x920C, 0xB00C, 0x360F, 0x3C0F, 0xBA0C, 0x280F, 0xAE0C, 0xA40C, 0x220F, 0xE00C,
        0x660F, 0x6C0F, 0xEA0C, 0x780F, 0xFE0C, 0xF40C, 0x720F, 0x500F, 0xD60C, 0xDC0C, 0x5A0F,
        0xC80C, 0x4E0F, 0x440F, 0xC20C, 0x400C, 0xC60F, 0xCC0F, 0x4A0C, 0xD80F, 0x5E0C, 0x540C,
        0xD20F, 0xF00F, 0x760C, 0x7C0C, 0xFA0F, 0x680C, 0xEE0F, 0xE40F, 0x620C, 0xA00F, 0x260C,
        0x2C0C, 0xAA0F, 0x380C, 0xBE0F, 0xB40F, 0x320C, 0x100C, 0x960F, 0x9C0F, 0x1A0C, 0x880F,
        0x0E0C, 0x040C, 0x820F,
    },
    {
        0x0000, 0x8017, 0x802B, 0x003C, 0x8053, 0x0044, 0x0078, 0x806F, 0x80A3, 0x00B4, 0x0088,
        0x809F, 0x00F0, 0x80E7, 0x80DB, 0x00CC, 0x8143, 0x0154, 0x0168, 0x817F, 0x0110, 0x8107,
        0x813B, 0x012C, 0x01E0, 0x81F7, 0x81CB, 0x01DC, 0x81B3, 0x01A4, 0x0198, 0x818F, 0x8283,
        0x0294, 0x02A8, 0x82BF, 0x02D0, 0x82C7, 0x82FB, 0x02EC, 0x0220, 0x8237, 0x820B, 0x021C,
        0x8273, 0x0264, 0x0258, 0x824F, 0x03C0, 0x83D7, 0x83EB, 0x03FC, 0x8393, 0x0384, 0x03B8,
        0x83AF, 0x8363, 0x0374, 0x0348, 0x835F, 0x0330, 0x8327, 0x831B, 0x030C, 0x8503, 0x0514,
        0x0528, 0x853F, 0x0550, 0x8547, 0x857B, 0x056C, 0x05A0, 0x85B7, 0x858B, 0x059C, 0x85F3,
        0x05E4, 0x05D8, 0x85CF, 0x0440, 0x8457, 0x846B, 0x047C, 0x8413, 0x0404, 0x0438, 0x842F,
        0x84E3, 0x04F4, 0x04C8, 0x84DF, 0x04B0, 0x84A7, 0x849B, 0x048C, 0x0780, 0x8797, 0x87AB,
        0x07BC, 0x87D3, 0x07C4, 0x07F8, 0x87EF, 0x8723, 0x0734, 0x0708, 0x871F, 0x0770, 0x8767,
        0x875B, 0x074C, 0x86C3, 0x06D4, 0x06E8, 0x86FF, 0x0690, 0x8687, 0x86BB, 0x06AC, 0x0660,
        0x8677, 0x864B, 0x065C, 0x8633, 0x0624, 0x0618, 0x860F, 0x8A03, 0x0A14, 0x0A28, 0x8A3F,
        0x0A50, 0x8A47, 0x8A7B, 0x0A6C, 0x0AA0, 0x8AB7, 0x8A8B, 0x0A9C, 0x8AF3, 0x0AE4, 0x0AD8,
        0x8ACF, 0x0B40, 0x8B57, 0x8B6B, 0x0B7C, 0x8B13, 0x0B04, 0x0B38, 0x8B2F, 0x8BE3, 0x0BF4,
        0x0BC8, 0x8BDF, 0x0BB0, 0x8BA7, 0x8B9B, 0x0B8C, 0x0880, 0x8897, 0x88AB, 0x08BC, 0x88D3,
        0x08C4, 0x08F8, 0x88EF, 0x8823, 0x0834, 0x0808, 0x881F, 0x0870, 0x8867, 0x885B, 0x084C,
        0x89C3, 0x09D4, 0x09E8, 0x89FF, 0x0990, 0x8987, 0x89BB, 0x09AC, 0x0960, 0x8977, 0x894B,
        0x095C, 0x8933, 0x0924, 0x0918, 0x890F, 0x0F00, 0x8F17, 0x8F2B, 0x0F3C, 0x8F53, 0x0F44,
        0x0F78, 0x8F6F, 0x8FA3, 0x0FB4, 0x0F88, 0x8F9F, 0x0FF0, 0x8FE7, 0x8FDB, 0x0FCC, 0x8E43,
        0x0E54, 0x0E68, 0x8E7F, 0x0E10, 0x8E07, 0x8E3B, 0x0E2C, 0x0EE0, 0x8EF7, 0x8ECB, 0x0EDC,
        0x8EB3, 0x0EA4, 0x0E98, 0x8E8F, 0x8D83, 0x0D94, 0x0DA8, 0x8DBF, 0x0DD0, 0x8DC7, 0x8DFB,
        0x0DEC, 0x0D20, 0x8D37, 0x8D0B, 0x0D1C, 0x8D73, 0x0D64, 0x0D58, 0x8D4F, 0x0CC0, 0x8CD7,
        0x8CEB, 0x0CFC, 0x8C93, 0x0C84, 0x0CB8, 0x8CAF, 0x8C63, 0x0C74, 0x0C48, 0x8C5F, 0x0C30,
        0x8C27, 0x8C1B, 0x0C0C,
    },
    {
        0x0000, 0x9403, 0xA803, 0x3C00, 0xD003, 0x4400, 0x7800, 0xEC03, 0x2003, 0xB400, 0x8800,
        0x1C03, 0xF000, 0x6403, 0x5803, 0xCC00, 0x4006, 0xD405, 0xE805, 0x7C06, 0x9005, 0x0406,
        0x3806, 0xAC05, 0x6005, 0xF406, 0xC806, 0x5C05, 0xB006, 0x2405, 0x1805, 0x8C06, 0x800C,
        0x140F, 0x280F, 0xBC0C, 0x500F, 0xC40C, 0xF80C, 0x6C0F, 0xA00F, 0x340C, 0x080C, 0x9C0F,
        0x700C, 0xE40F, 0xD80F, 0x4C0C, 0xC00A, 0x5409, 0x6809, 0xFC0A, 0x1009, 0x840A, 0xB80A,
        0x2C09, 0xE009, 0x740A, 0x480A, 0xDC09, 0x300A, 0xA409, 0x9809, 0x0C0A, 0x801D, 0x141E,
        0x281E, 0xBC1D, 0x501E, 0xC41D, 0xF81D, 0x6C1E, 0xA01E, 0x341D, 0x081D, 0x9C1E, 0x701D,
        0xE41E, 0xD81E, 0x4C1D, 0xC01B, 0x5418, 0x6818, 0xFC1B, 0x1018, 0x841B, 0xB81B, 0x2C18,
        0xE018, 0x741B, 0x481B, 0xDC18, 0x301B, 0xA418, 0x9818, 0x0C1B, 0x0011, 0x9412, 0xA812,
        0x3C11, 0xD012, 0x4411, 0x7811, 0xEC12, 0x2012, 0xB411, 0x8811, 0x1C12, 0xF011, 0x6412,
        0x5812, 0xCC11, 0x4017, 0xD414, 0xE814, 0x7C17, 0x9014, 0x0417, 0x3817, 0xAC14, 0x6014,
        0xF417, 0xC817, 0x5C14, 0xB017, 0x2414, 0x1814, 0x8C17, 0x803F, 0x143C, 0x283C, 0xBC3F,
        0x503C, 0xC43F, 0xF83F, 0x6C3C, 0xA03C, 0x343F, 0x083F, 0x9C3C, 0x703F, 0xE43C, 0xD83C,
        0x4C3F, 0xC039, 0x543A, 0x683A, 0xFC39, 0x103A, 0x8439, 0xB839, 0x2C3A, 0xE03A, 0x7439,
        0x4839, 0xDC3A, 0x3039, 0xA43A, 0x983A, 0x0C39, 0x0033, 0x9430, 0xA830, 0x3C33, 0xD030,
        0x4433, 0x7833, 0xEC30, 0x2030, 0xB433, 0x8833, 0x1C30, 0xF033, 0x6430, 0x5830, 0xCC33,
        0x4035, 0xD436, 0xE836, 0x7C35, 0x9036, 0x0435, 0x3835, 0xAC36, 0x6036, 0xF435, 0xC835,
        0x5C36, 0xB035, 0x2436, 0x1836, 0x8C35, 0x0022, 0x9421, 0xA821, 0x3C22, 0xD021, 0x4422,
        0x7822, 0xEC21, 0x2021, 0xB422, 0x8822, 0x1C21, 0xF022, 0x6421, 0x5821, 0xCC22, 0x4024,
        0xD427, 0xE827, 0x7C24, 0x9027, 0x0424, 0x3824, 0xAC27, 0x6027, 0xF424, 0xC824, 0x5C27,
        0xB024, 0x2427, 0x1827, 0x8C24, 0x802E, 0x142D, 0x282D, 0xBC2E, 0x502D, 0xC42E, 0xF82E,
        0x6C2D, 0xA02D, 0x342E, 0x082E, 0x9C2D, 0x702E, 0xE42D, 0xD82D, 0x4C2E, 0xC028, 0x542B,
        0x682B, 0xFC28, 0x102B, 0x8428, 0xB828, 0x2C2B, 0xE02B, 0x7428, 0x4828, 0xDC2B, 0x3028,
        0xA42B, 0x982B, 0x0C28,
    },
    {
        0x0000, 0x807B, 0x80F3, 0x0088, 0x81E3, 0x0198, 0x0110, 0x816B, 0x83C3, 0x03B8, 0x0330,
        0x834B, 0x0220, 0x825B, 0x82D3, 0x02A8, 0x8783, 0x07F8, 0x0770, 0x870B, 0x0660, 0x861B,
        0x8693, 0x06E8, 0x0440, 0x843B, 0x84B3, 0x04C8, 0x85A3, 0x05D8, 0x0550, 0x852B, 0x8F03,
        0x0F78, 0x0FF0, 0x8F8B, 0x0EE0, 0x8E9B, 0x8E13, 0x0E68, 0x0CC0, 0x8CBB, 0x8C33, 0x0C48,
        0x8D23, 0x0D58, 0x0DD0, 0x8DAB, 0x0880, 0x88FB, 0x8873, 0x0808, 0x8963, 0x0918, 0x0990,
        0x89EB, 0x8B43, 0x0B38, 0x0BB0, 0x8BCB, 0x0AA0, 0x8ADB, 0x8A53, 0x0A28, 0x9E03, 0x1E78,
        0x1EF0, 0x9E8B, 0x1FE0, 0x9F9B, 0x9F13, 0x1F68, 0x1DC0, 0x9DBB, 0x9D33, 0x1D48, 0x9C23,
        0x1C58, 0x1CD0, 0x9CAB, 0x1980, 0x99FB, 0x9973, 0x1908, 0x9863, 0x1818, 0x1890, 0x98EB,
        0x9A43, 0x1A38, 0x1AB0, 0x9ACB, 0x1BA0, 0x9BDB, 0x9B53, 0x1B28, 0x1100, 0x917B, 0x91F3,
        0x1188, 0x90E3, 0x1098, 0x1010, 0x906B, 0x92C3, 0x12B8, 0x1230, 0x924B, 0x1320, 0x935B,
        0x93D3, 0x13A8, 0x9683, 0x16F8, 0x1670, 0x960B, 0x1760, 0x971B, 0x9793, 0x17E8, 0x1540,
        0x953B, 0x95B3, 0x15C8, 0x94A3, 0x14D8, 0x1450, 0x942B, 0xBC03, 0x3C78, 0x3CF0, 0xBC8B,
        0x3DE0, 0xBD9B, 0xBD13, 0x3D68, 0x3FC0, 0xBFBB, 0xBF33, 0x3F48, 0xBE23, 0x3E58, 0x3ED0,
        0xBEAB, 0x3B80, 0xBBFB, 0xBB73, 0x3B08, 0xBA63, 0x3A18, 0x3A90, 0xBAEB, 0xB843, 0x3838,
        0x38B0, 0xB8CB, 0x39A0, 0xB9DB, 0xB953, 0x3928, 0x3300, 0xB37B, 0xB3F3, 0x3388, 0xB2E3,
        0x3298, 0x3210, 0xB26B, 0xB0C3, 0x30B8, 0x3030, 0xB04B, 0x3120, 0xB15B, 0xB1D3, 0x31A8,
        0xB483, 0x34F8, 0x3470, 0xB40B, 0x3560, 0xB51B, 0xB593, 0x35E8, 0x3740, 0xB73B, 0xB7B3,
        0x37C8, 0xB6A3, 0x36D8, 0x3650, 0xB62B, 0x2200, 0xA27B, 0xA2F3, 0x2288, 0xA3E3, 0x2398,
        0x2310, 0xA36B, 0xA1C3, 0x21B8, 0x2130, 0xA14B, 0x2020, 0xA05B, 0xA0D3, 0x20A8, 0xA583,
        0x25F8, 0x2570, 0xA50B, 0x2460, 0xA41B, 0xA493, 0x24E8, 0x2640, 0xA63B, 0xA6B3, 0x26C8,
        0xA7A3, 0x27D8, 0x2750, 0xA72B, 0xAD03, 0x2D78, 0x2DF0, 0xAD8B, 0x2CE0, 0xAC9B, 0xAC13,
        0x2C68, 0x2EC0, 0xAEBB, 0xAE33, 0x2E48, 0xAF23, 0x2F58, 0x2FD0, 0xAFAB, 0x2A80, 0xAAFB,
        0xAA73, 0x2A08, 0xAB63, 0x2B18, 0x2B90, 0xABEB, 0xA943, 0x2938, 0x29B0, 0xA9CB, 0x28A0,
        0xA8DB, 0xA853, 0x2828,
    },
    {
        0x0000, 0xF803, 0x7003, 0x8800, 0xE006, 0x1805, 0x9005, 0x6806, 0x4009, 0xB80A, 0x300A,
        0xC809, 0xA00F, 0x580C, 0xD00C, 0x280F, 0x8012, 0x7811, 0xF011, 0x0812, 0x6014, 0x9817,
        0x1017, 0xE814, 0xC01B, 0x3818, 0xB018, 0x481B, 0x201D, 0xD81E, 0x501E, 0xA81D, 0x8021,
        0x7822, 0xF022, 0x0821, 0x6027, 0x9824, 0x1024, 0xE827, 0xC028, 0x382B, 0xB02B, 0x4828,
        0x202E, 0xD82D, 0x502D, 0xA82E, 0x0033, 0xF830, 0x7030, 0x8833, 0xE035, 0x1836, 0x9036,
        0x6835, 0x403A, 0xB839, 0x3039, 0xC83A, 0xA03C, 0x583F, 0xD03F, 0x283C, 0x8047, 0x7844,
        0xF044, 0x0847, 0x6041, 0x9842, 0x1042, 0xE841, 0xC04E, 0x384D, 0xB04D, 0x484E, 0x2048,
        0xD84B, 0x504B, 0xA848, 0x0055, 0xF856, 0x7056, 0x8855, 0xE053, 0x1850, 0x9050, 0x6853,
        0x405C, 0xB85F, 0x305F, 0xC85C, 0xA05A, 0x5859, 0xD059, 0x285A, 0x0066, 0xF865, 0x7065,
        0x8866, 0xE060, 0x1863, 0x9063, 0x6860, 0x406F, 0xB86C, 0x306C, 0xC86F, 0xA069, 0x586A,
        0xD06A, 0x2869, 0x8074, 0x7877, 0xF077, 0x0874, 0x6072, 0x9871, 0x1071, 0xE872, 0xC07D,
        0x387E, 0xB07E, 0x487D, 0x207B, 0xD878, 0x5078, 0xA87B, 0x808B, 0x7888, 0xF088, 0x088B,
        0x608D, 0x988E, 0x108E, 0xE88D, 0xC082, 0x3881, 0xB081, 0x4882, 0x2084, 0xD887, 0x5087,
        0xA884, 0x0099, 0xF89A, 0x709A, 0x8899, 0xE09F, 0x189C, 0x909C, 0x689F, 0x4090, 0xB893,
        0x3093, 0xC890, 0xA096, 0x5895, 0xD095, 0x2896, 0x00AA, 0xF8A9, 0x70A9, 0x88AA, 0xE0AC,
        0x18AF, 0x90AF, 0x68AC, 0x40A3, 0xB8A0, 0x30A0, 0xC8A3, 0xA0A5, 0x58A6, 0xD0A6, 0x28A5,
        0x80B8, 0x78BB, 0xF0BB, 0x08B8, 0x60BE, 0x98BD, 0x10BD, 0xE8BE, 0xC0B1, 0x38B2, 0xB0B2,
        0x48B1, 0x20B7, 0xD8B4, 0x50B4, 0xA8B7, 0x00CC, 0xF8CF, 0x70CF, 0x88CC, 0xE0CA, 0x18C9,
        0x90C9, 0x68CA, 0x40C5, 0xB8C6, 0x30C6, 0xC8C5, 0xA0C3, 0x58C0, 0xD0C0, 0x28C3, 0x80DE,
        0x78DD, 0xF0DD, 0x08DE, 0x60D8, 0x98DB, 0x10DB, 0xE8D8, 0xC0D7, 0x38D4, 0xB0D4, 0x48D7,
        0x20D1, 0xD8D2, 0x50D2, 0xA8D1, 0x80ED, 0x78EE, 0xF0EE, 0x08ED, 0x60EB, 0x98E8, 0x10E8,
        0xE8EB, 0xC0E4, 0x38E7, 0xB0E7, 0x48E4, 0x20E2, 0xD8E1, 0x50E1, 0xA8E2, 0x00FF, 0xF8FC,
        0x70FC, 0x88FF, 0xE0F9, 0x18FA, 0x90FA, 0x68F9, 0x40F6, 0xB8F5, 0x30F5, 0xC8F6, 0xA0F0,
        0x58F3, 0xD0F3, 0x28F0,
    },
    {
        0x0000, 0x8113, 0x8223, 0x0330, 0x8443, 0x0550, 0x0660, 0x8773, 0x8883, 0x0990, 0x0AA0,
        0x8BB3, 0x0CC0, 0x8DD3, 0x8EE3, 0x0FF0, 0x9103, 0x1010, 0x1320, 0x9233, 0x1540, 0x9453,
        0x9763, 0x1670, 0x1980, 0x9893, 0x9BA3, 0x1AB0, 0x9DC3, 0x1CD0, 0x1FE0, 0x9EF3, 0xA203,
        0x2310, 0x2020, 0xA133, 0x2640, 0xA753, 0xA463, 0x2570, 0x2A80, 0xAB93, 0xA8A3, 0x29B0,
        0xAEC3, 0x2FD0, 0x2CE0, 0xADF3, 0x3300, 0xB213, 0xB123, 0x3030, 0xB743, 0x3650, 0x3560,
        0xB473, 0xBB83, 0x3A90, 0x39A0, 0xB8B3, 0x3FC0, 0xBED3, 0xBDE3, 0x3CF0, 0xC403, 0x4510,
        0x4620, 0xC733, 0x4040, 0xC153, 0xC263, 0x4370, 0x4C80, 0xCD93, 0xCEA3, 0x4FB0, 0xC8C3,
        0x49D0, 0x4AE0, 0xCBF3, 0x5500, 0xD413, 0xD723, 0x5630, 0xD143, 0x5050, 0x5360, 0xD273,
        0xDD83, 0x5C90, 0x5FA0, 0xDEB3, 0x59C0, 0xD8D3, 0xDBE3, 0x5AF0, 0x6600, 0xE713, 0xE423,
        0x6530, 0xE243, 0x6350, 0x6060, 0xE173, 0xEE83, 0x6F90, 0x6CA0, 0xEDB3, 0x6AC0, 0xEBD3,
        0xE8E3, 0x69F0, 0xF703, 0x7610, 0x7520, 0xF433, 0x7340, 0xF253, 0xF163, 0x7070, 0x7F80,
        0xFE93, 0xFDA3, 0x7CB0, 0xFBC3, 0x7AD0, 0x79E0, 0xF8F3, 0x0803, 0x8910, 0x8A20, 0x0B33,
        0x8C40, 0x0D53, 0x0E63, 0x8F70, 0x8080, 0x0193, 0x02A3, 0x83B0, 0x04C3, 0x85D0, 0x86E0,
        0x07F3, 0x9900, 0x1813, 0x1B23, 0x9A30, 0x1D43, 0x9C50, 0x9F60, 0x1E73, 0x1183, 0x9090,
        0x93A0, 0x12B3, 0x95C0, 0x14D3, 0x17E3, 0x96F0, 0xAA00, 0x2B13, 0x2823, 0xA930, 0x2E43,
        0xAF50, 0xAC60, 0x2D73, 0x2283, 0xA390, 0xA0A0, 0x21B3, 0xA6C0, 0x27D3, 0x24E3, 0xA5F0,
        0x3B03, 0xBA10, 0xB920, 0x3833, 0xBF40, 0x3E53, 0x3D63, 0xBC70, 0xB380, 0x3293, 0x31A3,
        0xB0B0, 0x37C3, 0xB6D0, 0xB5E0, 0x34F3, 0xCC00, 0x4D13, 0x4E23, 0xCF30, 0x4843, 0xC950,
        0xCA60, 0x4B73, 0x4483, 0xC590, 0xC6A0, 0x47B3, 0xC0C0, 0x41D3, 0x42E3, 0xC3F0, 0x5D03,
        0xDC10, 0xDF20, 0x5E33, 0xD940, 0x5853, 0x5B63, 0xDA70, 0xD580, 0x5493, 0x57A3, 0xD6B0,
        0x51C3, 0xD0D0, 0xD3E0, 0x52F3, 0x6E03, 0xEF10, 0xEC20, 0x6D33, 0xEA40, 0x6B53, 0x6863,
        0xE970, 0xE680, 0x6793, 0x64A3, 0xE5B0, 0x62C3, 0xE3D0, 0xE0E0, 0x61F3, 0xFF00, 0x7E13,
        0x7D23, 0xFC30, 0x7B43, 0xFA50, 0xF960, 0x7873, 0x7783, 0xF690, 0xF5A0, 0x74B3, 0xF3C0,
        0x72D3, 0x71E3, 0xF0F0,
    },
    {
        0x0000, 0x1006, 0x200C, 0x300A, 0x4018, 0x501E, 0x6014, 0x7012, 0x8030, 0x9036, 0xA03C,
        0xB03A, 0xC028, 0xD02E, 0xE024, 0xF022, 0x8065, 0x9063, 0xA069, 0xB06F, 0xC07D, 0xD07B,
        0xE071, 0xF077, 0x0055, 0x1053, 0x2059, 0x305F, 0x404D, 0x504B, 0x6041, 0x7047, 0x80CF,
        0x90C9, 0xA0C3, 0xB0C5, 0xC0D7, 0xD0D1, 0xE0DB, 0xF0DD, 0x00FF, 0x10F9, 0x20F3, 0x30F5,
        0x40E7, 0x50E1, 0x60EB, 0x70ED, 0x00AA, 0x10AC, 0x20A6, 0x30A0, 0x40B2, 0x50B4, 0x60BE,
        0x70B8, 0x809A, 0x909C, 0xA096, 0xB090, 0xC082, 0xD084, 0xE08E, 0xF088, 0x819B, 0x919D,
        0xA197, 0xB191, 0xC183, 0xD185, 0xE18F, 0xF189, 0x01AB, 0x11AD, 0x21A7, 0x31A1, 0x41B3,
        0x51B5, 0x61BF, 0x71B9, 0x01FE, 0x11F8, 0x21F2, 0x31F4, 0x41E6, 0x51E0, 0x61EA, 0x71EC,
        0x81CE, 0x91C8, 0xA1C2, 0xB1C4, 0xC1D6, 0xD1D0, 0xE1DA, 0xF1DC, 0x0154, 0x1152, 0x2158,
        0x315E, 0x414C, 0x514A, 0x6140, 0x7146, 0x8164, 0x9162, 0xA168, 0xB16E, 0xC17C, 0xD17A,
        0xE170, 0xF176, 0x8131, 0x9137, 0xA13D, 0xB13B, 0xC129, 0xD12F, 0xE125, 0xF123, 0x0101,
        0x1107, 0x210D, 0x310B, 0x4119, 0x511F, 0x6115, 0x7113, 0x8333, 0x9335, 0xA33F, 0xB339,
        0xC32B, 0xD32D, 0xE327, 0xF321, 0x0303, 0x1305, 0x230F, 0x3309, 0x431B, 0x531D, 0x6317,
        0x7311, 0x0356, 0x1350, 0x235A, 0x335C, 0x434E, 0x5348, 0x6342, 0x7344, 0x8366, 0x9360,
        0xA36A, 0xB36C, 0xC37E, 0xD378, 0xE372, 0xF374, 0x03FC, 0x13FA, 0x23F0, 0x33F6, 0x43E4,
        0x53E2, 0x63E8, 0x73EE, 0x83CC, 0x93CA, 0xA3C0, 0xB3C6, 0xC3D4, 0xD3D2, 0xE3D8, 0xF3DE,
        0x8399, 0x939F, 0xA395, 0xB393, 0xC381, 0xD387, 0xE38D, 0xF38B, 0x03A9, 0x13AF, 0x23A5,
        0x33A3, 0x43B1, 0x53B7, 0x63BD, 0x73BB, 0x02A8, 0x12AE, 0x22A4, 0x32A2, 0x42B0, 0x52B6,
        0x62BC, 0x72BA, 0x8298, 0x929E, 0xA294, 0xB292, 0xC280, 0xD286, 0xE28C, 0xF28A, 0x82CD,
        0x92CB, 0xA2C1, 0xB2C7, 0xC2D5, 0xD2D3, 0xE2D9, 0xF2DF, 0x02FD, 0x12FB, 0x22F1, 0x32F7,
        0x42E5, 0x52E3, 0x62E9, 0x72EF, 0x8267, 0x9261, 0xA26B, 0xB26D, 0xC27F, 0xD279, 0xE273,
        0xF275, 0x0257, 0x1251, 0x225B, 0x325D, 0x424F, 0x5249, 0x6243, 0x7245, 0x0202, 0x1204,
        0x220E, 0x3208, 0x421A, 0x521C, 0x6216, 0x7210, 0x8232, 0x9234, 0xA23E, 0xB238, 0xC22A,
        0xD22C, 0xE226, 0xF220,
    },
#endif
};

static uint32_t crc16_run(uint32_t c, const uint8_t *p, size_t n)
{
    size_t i = 0;
#if FLACOD_CRC_SLICES == 8
    for (; i + 8 <= n; i += 8) {
        c = crc16_tab[7][(c >> 8) ^ p[i]] ^ crc16_tab[6][(c & 0xFF) ^ p[i + 1]] ^
            crc16_tab[5][p[i + 2]] ^ crc16_tab[4][p[i + 3]] ^ crc16_tab[3][p[i + 4]] ^
            crc16_tab[2][p[i + 5]] ^ crc16_tab[1][p[i + 6]] ^ crc16_tab[0][p[i + 7]];
    }
#endif
    for (; i < n; i++) {
        c = ((c << 8) ^ crc16_tab[0][(c >> 8) ^ p[i]]) & 0xFFFF;
    }
    return c;
}

/* RFC 1321 */
static const uint32_t md5_k[64] = {
    0xD76AA478, 0xE8C7B756, 0x242070DB, 0xC1BDCEEE, 0xF57C0FAF, 0x4787C62A, 0xA8304613, 0xFD469501,
    0x698098D8, 0x8B44F7AF, 0xFFFF5BB1, 0x895CD7BE, 0x6B901122, 0xFD987193, 0xA679438E, 0x49B40821,
    0xF61E2562, 0xC040B340, 0x265E5A51, 0xE9B6C7AA, 0xD62F105D, 0x02441453, 0xD8A1E681, 0xE7D3FBC8,
    0x21E1CDE6, 0xC33707D6, 0xF4D50D87, 0x455A14ED, 0xA9E3E905, 0xFCEFA3F8, 0x676F02D9, 0x8D2A4C8A,
    0xFFFA3942, 0x8771F681, 0x6D9D6122, 0xFDE5380C, 0xA4BEEA44, 0x4BDECFA9, 0xF6BB4B60, 0xBEBFBC70,
    0x289B7EC6, 0xEAA127FA, 0xD4EF3085, 0x04881D05, 0xD9D4D039, 0xE6DB99E5, 0x1FA27CF8, 0xC4AC5665,
    0xF4292244, 0x432AFF97, 0xAB9423A7, 0xFC93A039, 0x655B59C3, 0x8F0CCC92, 0xFFEFF47D, 0x85845DD1,
    0x6FA87E4F, 0xFE2CE6E0, 0xA3014314, 0x4E0811A1, 0xF7537E82, 0xBD3AF235, 0x2AD7D2BB, 0xEB86D391,
};
#define ROL(v, r) ((v) << (r) | (v) >> (32 - (r)))
#define MD5_STEP(F, a, b, c, d, x, k, r)                                                           \
    {                                                                                              \
        a += (x) + (k);                                                                            \
        a += F(b, c, d);                                                                           \
        a = b + ROL(a, r);                                                                         \
    }
#define MD5_STEPG(a, b, c, d, x, k, r)                                                             \
    {                                                                                              \
        a += (x) + (k) + (c & ~d);                                                                 \
        a += (b & d);                                                                              \
        a = b + ROL(a, r);                                                                         \
    }
#define MD5_F(b, c, d) (d ^ (b & (c ^ d)))
#define MD5_H(b, c, d) (b ^ (c ^ d))
#define MD5_I(b, c, d) (c ^ (b | ~d))
typedef FlacodMd5 Md5;

static void md5_block(Md5 *m, const uint8_t *p)
{
    uint32_t w[16], a = m->a, b = m->b, c = m->c, d = m->d;
    for (int i = 0; i < 16; i++) {
        w[i] = (uint32_t)p[4 * i] | (uint32_t)p[4 * i + 1] << 8 | (uint32_t)p[4 * i + 2] << 16 |
               (uint32_t)p[4 * i + 3] << 24;
    }
    for (int i = 0; i < 16; i += 4) {
        MD5_STEP(MD5_F, a, b, c, d, w[i], md5_k[i], 7)
        MD5_STEP(MD5_F, d, a, b, c, w[i + 1], md5_k[i + 1], 12)
        MD5_STEP(MD5_F, c, d, a, b, w[i + 2], md5_k[i + 2], 17)
        MD5_STEP(MD5_F, b, c, d, a, w[i + 3], md5_k[i + 3], 22)
    }
    for (int i = 16; i < 32; i += 4) {
        MD5_STEPG(a, b, c, d, w[(5 * i + 1) & 15], md5_k[i], 5)
        MD5_STEPG(d, a, b, c, w[(5 * i + 6) & 15], md5_k[i + 1], 9)
        MD5_STEPG(c, d, a, b, w[(5 * i + 11) & 15], md5_k[i + 2], 14)
        MD5_STEPG(b, c, d, a, w[(5 * i + 16) & 15], md5_k[i + 3], 20)
    }
    for (int i = 32; i < 48; i += 4) {
        MD5_STEP(MD5_H, a, b, c, d, w[(3 * i + 5) & 15], md5_k[i], 4)
        MD5_STEP(MD5_H, d, a, b, c, w[(3 * i + 8) & 15], md5_k[i + 1], 11)
        MD5_STEP(MD5_H, c, d, a, b, w[(3 * i + 11) & 15], md5_k[i + 2], 16)
        MD5_STEP(MD5_H, b, c, d, a, w[(3 * i + 14) & 15], md5_k[i + 3], 23)
    }
    for (int i = 48; i < 64; i += 4) {
        MD5_STEP(MD5_I, a, b, c, d, w[(7 * i) & 15], md5_k[i], 6)
        MD5_STEP(MD5_I, d, a, b, c, w[(7 * i + 7) & 15], md5_k[i + 1], 10)
        MD5_STEP(MD5_I, c, d, a, b, w[(7 * i + 14) & 15], md5_k[i + 2], 15)
        MD5_STEP(MD5_I, b, c, d, a, w[(7 * i + 21) & 15], md5_k[i + 3], 21)
    }
    m->a += a;
    m->b += b;
    m->c += c;
    m->d += d;
}

static void md5_bytes(Md5 *m, const uint8_t *p, size_t n)
{
    m->bytes += n;
    if (m->n) {
        size_t k = 64 - m->n;
        if (k > n) {
            k = n;
        }
        memcpy(m->buf + m->n, p, k);
        m->n += (uint32_t)k;
        p += k;
        n -= k;
        if (m->n < 64) {
            return;
        }
        md5_block(m, m->buf);
        m->n = 0;
    }
    for (; n >= 64; p += 64, n -= 64) {
        md5_block(m, p);
    }
    memcpy(m->buf, p, n);
    m->n = (uint32_t)n;
}

static void md5_finish(Md5 *m, uint8_t out[16])
{
    uint64_t bits = m->bytes * 8;
    uint8_t pad[72] = { 0x80 };
    size_t k = (m->n < 56 ? 56 : 120) - m->n;
    for (int i = 0; i < 8; i++) {
        pad[k + (size_t)i] = (uint8_t)(bits >> (8 * i));
    }
    md5_bytes(m, pad, k + 8);
    uint32_t v[4] = { m->a, m->b, m->c, m->d };
    for (int i = 0; i < 16; i++) {
        out[i] = (uint8_t)(v[i >> 2] >> (8 * (i & 3)));
    }
}

/* the audio as 8.2 hashes it: interleaved, little-endian, each sample sign-extended to whole
 * bytes */
static void md5_frame(Flacod *d, uint32_t n)
{
    Md5 *m = &d->md5;
    const unsigned ch = d->info.channels, by = (d->info.bits + 7u) / 8;
    uint8_t t[192];
    size_t k = 0;
    for (uint32_t i = 0; i < n; i++) {
        for (unsigned c = 0; c < ch; c++) {
            uint32_t v = (uint32_t)d->out[c][i];
            for (unsigned j = 0; j < by; j++) {
                t[k++] = (uint8_t)(v >> (8 * j));
            }
            if (k > sizeof t - 4) {
                md5_bytes(m, t, k);
                k = 0;
            }
        }
    }
    md5_bytes(m, t, k);
}
#endif

/* ------------------------------------------------------------ bit reader */

/* input offset of p */
static inline uint64_t at(const Flacod *d)
{
    return d->buf_off + (uint64_t)(d->p - d->buf);
}
#if FLACOD_CHECKS
/* input offset of the next whole byte (the zero bytes fed in after the end count as input) */
static inline uint64_t pos(const Flacod *d)
{
    return at(d) + d->pad - (uint64_t)d->bits / 8u;
}

/* the CRC-16 up to input offset `upto`, from the bytes kept back from earlier buffers and then
 * from the current one */
static void crc_feed(Flacod *d, uint64_t upto)
{
    uint32_t c = d->crc;
    if (upto > at(d)) {
        upto = at(d); /* (a stream cut short: not the zeros fed in after its end) */
    }
    if (d->tail_n && d->crc_from < d->tail_off + d->tail_n) {
        uint64_t e = d->tail_off + d->tail_n < upto ? d->tail_off + d->tail_n : upto;
        if (e > d->crc_from) {
            c = crc16_run(c, d->tail + (d->crc_from - d->tail_off), (size_t)(e - d->crc_from));
            d->crc_from = e;
        }
    }
    if (upto > d->crc_from && d->crc_from >= d->buf_off) {
        c = crc16_run(c, d->buf + (d->crc_from - d->buf_off), (size_t)(upto - d->crc_from));
        d->crc_from = upto;
    }
    d->crc = (uint16_t)c;
}
/* the buffer is about to be replaced: all of it but its last eight bytes has been read (the
 * cache holds seven bytes at most), so that goes into the CRC now and the rest is kept back */
COLD static void crc_keep(Flacod *d)
{
    uint64_t end = at(d);
    if (end >= 8 && end - 8 > d->crc_from) {
        crc_feed(d, end - 8);
    }
    uint8_t t[sizeof d->tail];
    uint32_t n = 0;
    for (uint64_t o = d->crc_from; o < end && n < sizeof t; o++, n++) {
        t[n] = o >= d->buf_off ? d->buf[o - d->buf_off] : d->tail[o - d->tail_off];
    }
    memcpy(d->tail, t, n);
    d->tail_off = d->crc_from;
    d->tail_n = n;
}
#endif

static bool refill(Flacod *d)
{
    if (d->eof || d->mem_input) {
        return false;
    }
#if FLACOD_CHECKS
    if (d->in_frame) {
        crc_keep(d);
    }
#endif
    size_t got = d->io.read(d->io.user, d->rbuf, sizeof d->rbuf);
    if (!got || got > sizeof d->rbuf) {
        return false;
    }
    d->buf_off = at(d);
    d->buf = d->p = d->rbuf;
    d->end = d->rbuf + got;
    return true;
}

static inline uint32_t next_byte(Flacod *d)
{
    if (d->p == d->end && (d->eof || !refill(d))) {
        d->eof = true;
        d->pad++;
        return 0;
    }
    return *d->p++;
}

/* true once the decoder has used bits from beyond the end of the input (the reader fetches a few
 * bytes ahead, so plain eof is not an error) */
static inline bool past_end(const Flacod *d)
{
    return d->pad * 8u > (uint32_t)d->bits;
}

static inline void fill(Flacod *d)
{
    while (d->bits <= BBW - 8) {
        d->cache |= (bb_t)next_byte(d) << (BBW - 8 - d->bits);
        d->bits += 8;
    }
}

static inline uint32_t get(Flacod *d, int n) /* n <= 24 */
{
    if (!n) {
        return 0;
    }
    fill(d);
    uint32_t v = (uint32_t)(d->cache >> (BBW - n));
    d->cache <<= n;
    d->bits -= n;
    return v;
}

static uint32_t get_long(Flacod *d, int n) /* n <= 32 */
{
    return n > 24 ? get(d, n - 16) << 16 | get(d, 16) : get(d, n);
}

static inline int32_t get_signed(Flacod *d, int n) /* n <= 32 */
{
    if (!n) {
        return 0;
    }
    uint32_t v = get_long(d, n);
    return (int32_t)(v << (32 - n)) >> (32 - n);
}

static uint32_t unary(Flacod *d) /* count of 0 bits before a 1 */
{
    uint32_t q = 0;
    for (;;) {
        fill(d);
        if (d->cache) {
            uint32_t z = clzbb(d->cache);
            q += z;
            d->cache <<= z;
            d->cache <<= 1;
            d->bits -= (int)z + 1;
            return q;
        }
        q += (uint32_t)d->bits;
        d->bits = 0;
        if (d->pad > 8) {
            return q;
        }
    }
}

static void align(Flacod *d)
{
    int drop = d->bits & 7;
    d->cache <<= drop;
    d->bits -= drop;
}

static void reader_at(Flacod *d, const uint8_t *buf, const uint8_t *p, const uint8_t *end,
                      uint64_t buf_off)
{
    d->buf = buf;
    d->p = p;
    d->end = end;
    d->buf_off = buf_off;
    d->cache = 0;
    d->bits = 0;
    d->pad = 0;
    d->eof = false;
#if FLACOD_CHECKS
    d->in_frame = false;
    d->tail_n = 0;
#endif
}
/* ------------------------------------------------------------ Rice codes */

static inline uint32_t be32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}
#if BBW == 64
#define BE_WORD(p) ((uint64_t)be32(p) << 32 | be32((p) + 4))
#else
#define BE_WORD(p) be32(p)
#endif
/* Top the cache up from p without a branch: whole bytes until 0..7 bits of room are left. The
 * word read at p also leaves real stream bits beyond the count b (masked off before the
 * byte-wise reader sees the cache again). Needs b < BBW and a whole word readable at p. */
#define REFILL() (c |= BE_WORD(p) >> b, p += (BBW - 1 - b) >> 3, b |= BBW - 8)

#if BBW == 64
/* The 64-bit loop. After RICE64_BEGIN all 64 bits of c are stream bits. RICE64_NEXT reads one
 * code of at most 32 bits from c as it stands, and only then ORs in the word read at p, so that
 * the read (whose address follows from the code before) is not waited for by the count of
 * leading zeros that follows: c keeps at least 32 stream bits at its top throughout. FAIL runs
 * when the code is longer (nothing is consumed; c, b and p are as the byte-wise reader needs
 * them once c is masked to b bits). Each needs a whole word readable at p. */
#define RICE64_BEGIN()                                                                             \
    REFILL();                                                                                      \
    const uint32_t k1_ = k + 1, krs_ = 63 - k, kmask_ = (1u << k) - 1;
#define RICE64_NEXT(v, FAIL)                                                                       \
    {                                                                                              \
        bb_t w_ = BE_WORD(p) >> b;                                                                 \
        if (UNLIKELY(!(c >> (k + 32)))) {                                                          \
            FAIL;                                                                                  \
        }                                                                                          \
        uint32_t z_ = clz64(c);                                                                    \
        bb_t cw_ = c | w_;                                                                         \
        (v) = z_ << k | ((uint32_t)((cw_ << z_) >> krs_) & kmask_);                                \
        c = (cw_ << k1_) << z_;                                                                    \
        p += 7 - (b >> 3);                                                                         \
        b = ((b | (BBW - 8)) - (int)k1_) - (int)z_;                                                \
    }
#endif

/* count Rice-coded residuals with parameter k (RFC 9639 9.2.7.1, 9.2.7.3): the quotient in
 * unary, k low bits, then the zigzag fold undone. The bit cache lives in locals while at least
 * eight bytes are left in the caller's buffer; near its end, and for a code longer than the
 * cache, a residual is read through the byte-wise reader (which refills and pads). */
#define RICE_FAST_K (BBW == 64 ? 24 : 20) /* the largest parameter the fast loops take */
static void rice_run(Flacod *d, int32_t *out, uint32_t count, uint32_t k)
{
    int32_t *end = out + count;
    bb_t c = d->cache;
    int b = d->bits;
    const uint8_t *p = d->p, *e = d->end;
    while (out < end) {
        if (b < BBW && k <= RICE_FAST_K && (size_t)(e - p) >= 8) {
            const uint8_t *lim = e - 8;
#if BBW == 64
            RICE64_BEGIN()
            while (out < end && p <= lim) {
                uint32_t v;
                RICE64_NEXT(v, break)
                *out++ = (int32_t)(v >> 1) ^ -(int32_t)(v & 1);
            }
            if (out == end) {
                break;
            }
#else
            /* One refill a sample leaves 24 bits or more, so a code of up to 24 bits is read
             * without another look at the count; a longer one goes to the reader below. A
             * refill moves p by at most 3 bytes: m samples cannot take it past lim. */
            uint32_t m = (uint32_t)(lim - p) / 4 + 1;
            if (m > (uint32_t)(end - out)) {
                m = (uint32_t)(end - out);
            }
            int32_t *stop = out + m;
            const uint32_t k1 = k + 1, ks = 31 - k;
            bool is_long = false;
            do {
                REFILL();
                if (UNLIKELY(!(c >> (k + 8)))) {
                    is_long = true;
                    break;
                }
                uint32_t z = clz32(c);
                c <<= z;                                 /* the stop bit on top */
                uint32_t v = ((z - 1) << k) + (c >> ks); /* (its 1 << k makes z - 1 into z) */
                c <<= k1;
                b -= (int)(z + k1);
                *out++ = (int32_t)(v >> 1) ^ -(int32_t)(v & 1);
            } while (out < stop);
            if (!is_long) {
                continue;
            }
#endif
        }
        if (b < BBW) {
            c &= ~(~(bb_t)0 >> b); /* only counted bits for the byte-wise reader */
        }
        d->cache = c;
        d->bits = b;
        d->p = p;
        uint32_t q = unary(d);
        uint32_t v = k ? (q << k) | get_long(d, (int)k) : q;
        *out++ = (int32_t)(v >> 1) ^ -(int32_t)(v & 1);
        c = d->cache;
        b = d->bits;
        p = d->p;
        e = d->end;
    }
    if (b < BBW) {
        c &= ~(~(bb_t)0 >> b);
    }
    d->cache = c;
    d->bits = b;
    d->p = p;
}

/* ------------------------------------------------------------ frames */

static bool residual(Flacod *d, int32_t *out, uint32_t n, uint32_t order)
{
    uint32_t method = get(d, 2);
    if (method > 1) {
        return false;
    }
    int pbits = method ? 5 : 4;
    uint32_t escape = method ? 31 : 15;
    uint32_t porder = get(d, 4), parts = 1u << porder;
    if ((n & (parts - 1)) || (n >> porder) < order) {
        return false; /* RFC 9639 9.2.7: whole partitions, the first no shorter than the warm-up */
    }
    uint32_t i = order;
    for (uint32_t p = 0; p < parts; p++) {
        uint32_t end = (p + 1) * (n >> porder);
        uint32_t k = get(d, pbits);
        if (k == escape) {
            int w = (int)get(d, 5);
            for (; i < end; i++) {
                out[i] = get_signed(d, w);
            }
            continue;
        }
        if (end > i) {
            rice_run(d, out + i, end - i, k);
        }
        i = end;
        if (past_end(d)) {
            return false;
        }
    }
    return !past_end(d);
}

/* ------------------------------------------------------------ prediction */

/* x[0..n) holds residuals and x[-order..-1] the samples before them: add each sample's
 * prediction in place (RFC 9639 9.2.5 fixed, 9.2.6 linear). Unsigned arithmetic throughout:
 * the same values for a valid stream, and wrap-around instead of undefined behaviour for a
 * damaged one. */
static void fixed_restore(int32_t *x, uint32_t n, uint32_t order)
{
    int32_t *end = x + n;
#define U(i) ((uint32_t)x[i])
    switch (order) {
    case 1: {
        uint32_t a = U(-1);
        for (; x < end; x++) {
            a += U(0);
            *x = (int32_t)a;
        }
        break;
    }
    case 2: {
        uint32_t a = U(-1), d = a - U(-2);
        for (; x < end; x++) {
            d += U(0);
            a += d;
            *x = (int32_t)a;
        }
        break;
    }
    case 3: {
        uint32_t a = U(-1), d = a - U(-2), d2 = d - (U(-2) - U(-3));
        for (; x < end; x++) {
            d2 += U(0);
            d += d2;
            a += d;
            *x = (int32_t)a;
        }
        break;
    }
    case 4: {
        uint32_t a = U(-1), d = a - U(-2), d2 = d - (U(-2) - U(-3)),
                 d3 = d2 - (U(-2) - 2 * U(-3) + U(-4));
        for (; x < end; x++) {
            d3 += U(0);
            d2 += d3;
            d += d2;
            a += d;
            *x = (int32_t)a;
        }
        break;
    }
    default:
        break;
    }
#undef U
}

/* The taps of one prediction, oldest first, written out so that every compiler unrolls them
 * once `order` is a constant (dead branches fold away). TAPS(F, lo): F(j) for j = 31 .. lo. */
#define TAPS_8(F, j) F(j) F(j - 1) F(j - 2) F(j - 3) F(j - 4) F(j - 5) F(j - 6) F(j - 7)
#define TAPS_FROM_3(F) TAPS_8(F, 31) TAPS_8(F, 23) TAPS_8(F, 15) F(7) F(6) F(5) F(4) F(3)
#define TAPS_FROM_0(F) TAPS_FROM_3(F) F(2) F(1) F(0)

/* One linear-prediction loop with the order a constant after inlining. T is the type of the
 * sum: 32 bits when that is exact (lpc_wide() below), else 64. */
#define LPC_LOOP(NAME, T, ST)                                                                       \
    INLINE void NAME(int32_t *x, uint32_t n, const int32_t *c, int shift, const uint32_t order,     \
                     const bool unrolled)                                                           \
    {                                                                                               \
        int32_t k[32];                                                                              \
        for (uint32_t j = 0; j < 32; j++)                                                           \
            k[j] = j < order ? c[j] : 0;                                                            \
        if (unrolled) {                                                                             \
            for (int32_t *end = x + n; x < end; x++) {                                              \
                T sum = 0;                                                                          \
                TAPS_FROM_0(LPC_TAP_##NAME)                                                         \
                *x = (int32_t)((uint32_t) * x + (uint32_t)((ST)sum >> shift));                      \
            }                                                                                       \
        } else {                                                                                    \
            /* any order: the taps from the fourth on by a jump into the list; the newest three   \
             * samples stay in registers (a zero coefficient where the order is under three) */ \
            int32_t s1 = x[-1], s2 = order > 1 ? x[-2] : 0, s3 = order > 2 ? x[-3] : 0;             \
            for (int32_t *end = x + n; x < end; x++) {                                              \
                T sum = 0;                                                                          \
                DUFF_TAPS(order, DUFF_TAP_##NAME)                                                   \
                sum += MUL_##NAME(k[2], s3);                                                        \
                sum += MUL_##NAME(k[1], s2);                                                        \
                sum += MUL_##NAME(k[0], s1);                                                        \
                s3 = s2;                                                                            \
                s2 = s1;                                                                            \
                s1 = (int32_t)((uint32_t) * x + (uint32_t)((ST)sum >> shift));                      \
                *x = s1;                                                                            \
            }                                                                                       \
        }                                                                                           \
    }
#define DUFF_8(F, j)                                                                               \
    case (j) + 1:                                                                                  \
    F(j) FALLTHROUGH case (j):                                                                     \
    F((j) - 1) FALLTHROUGH case (j) - 1:                                                           \
    F((j) - 2) FALLTHROUGH case (j) - 2:                                                           \
    F((j) - 3) FALLTHROUGH case (j) - 3:                                                           \
    F((j) - 4) FALLTHROUGH case (j) - 4:                                                           \
    F((j) - 5) FALLTHROUGH case (j) - 5:                                                           \
    F((j) - 6) FALLTHROUGH case (j) - 6:                                                           \
        F((j) - 7) FALLTHROUGH
#define DUFF_TAPS(order, F)                                                                        \
    switch (order) {                                                                               \
    DUFF_8(F, 31) DUFF_8(F, 23) DUFF_8(F, 15) case 8:                                              \
    F(7) FALLTHROUGH case 7:                                                                       \
    F(6) FALLTHROUGH case 6:                                                                       \
    F(5) FALLTHROUGH case 5:                                                                       \
    F(4) FALLTHROUGH case 4:                                                                       \
        F(3) FALLTHROUGH default : break;                                                          \
    }
/* (the 32-bit product wraps for a damaged stream: unsigned, the same low bits) */
#define MUL_lpc32(a, b) ((uint32_t)(a) * (uint32_t)(b))
#define MUL_lpc64(a, b) ((uint64_t)((int64_t)(a) * (int64_t)(b)))
#define LPC_TAP_lpc32(j)                                                                           \
    if (order > (j))                                                                               \
        sum += MUL_lpc32(k[j], x[-1 - (j)]);
#define LPC_TAP_lpc64(j)                                                                           \
    if (order > (j))                                                                               \
        sum += MUL_lpc64(k[j], x[-1 - (j)]);
#define DUFF_TAP_lpc32(j) sum += MUL_lpc32(k[j], x[-1 - (j)]);
#define DUFF_TAP_lpc64(j) sum += MUL_lpc64(k[j], x[-1 - (j)]);
#if BBW != 64
LPC_LOOP(lpc32, uint32_t, int32_t)
#endif
LPC_LOOP(lpc64, uint64_t, int64_t)

/* FLACOD_LPC_UNROLL: the highest order with loops of its own (0 to 32). Higher orders take a
 * loop with a variable tap count. Each order costs code; the default covers the orders the
 * common encoder presets write (up to 12). Measured on a Cortex-M3 at -Os: 8.2 KB of code
 * with 12, 5.2 KB with 0 and about a tenth slower. */
#ifndef FLACOD_LPC_UNROLL
#define FLACOD_LPC_UNROLL 12
#endif
#define ORDER_CASES_4(F, N) F(N) F(N + 1) F(N + 2) F(N + 3)
#define ORDER_CASES(F)                                                                             \
    ORDER_CASES_4(F, 1)                                                                            \
    ORDER_CASES_4(F, 5)                                                                            \
    ORDER_CASES_4(F, 9)                                                                            \
    ORDER_CASES_4(F, 13)                                                                           \
    ORDER_CASES_4(F, 17) ORDER_CASES_4(F, 21) ORDER_CASES_4(F, 25) ORDER_CASES_4(F, 29)

#define LPC32_CASE(N)                                                                              \
    case N:                                                                                        \
        if (N <= FLACOD_LPC_UNROLL) {                                                              \
            lpc32(x, n, c, shift, N, true);                                                        \
            return;                                                                                \
        }                                                                                          \
        break;
#define LPC64_CASE(N)                                                                              \
    case N:                                                                                        \
        if (N <= FLACOD_LPC_UNROLL) {                                                              \
            lpc64(x, n, c, shift, N, true);                                                        \
            return;                                                                                \
        }                                                                                          \
        break;
#if BBW != 64
SCALAR static void lpc_restore32(int32_t *x, uint32_t n, const int32_t *c, int shift,
                                 uint32_t order)
{
    switch (order) {
        ORDER_CASES(LPC32_CASE) default : break;
    }
    lpc32(x, n, c, shift, order, false);
}
#endif
SCALAR static void lpc_restore64(int32_t *x, uint32_t n, const int32_t *c, int shift,
                                 uint32_t order)
{
    switch (order) {
        ORDER_CASES(LPC64_CASE) default : break;
    }
    lpc64(x, n, c, shift, order, false);
}

/* Does the prediction sum need more than 32 bits? A sample of `bps` bits is at most 2^(bps-1)
 * in size, so the sum is at most that times the sum of the coefficients' sizes. When this fits
 * in 31 bits, 32-bit arithmetic is exact (partial sums may wrap; the total does not). */
static bool lpc_wide(const int32_t *c, uint32_t order, int bps)
{
    uint32_t a = 0;
    for (uint32_t j = 0; j < order; j++) {
        a += (uint32_t)(c[j] < 0 ? -c[j] : c[j]);
    }
    return a > (0x7FFFFFFFu >> (bps - 1));
}

/* x[0..n) residuals to samples, by the predictor: order 0 none, `c` null fixed, else linear */
static void restore(int32_t *x, uint32_t n, const int32_t *c, uint32_t order, int shift, bool wide)
{
    if (!c) {
        fixed_restore(x, n, order);
    }
#if BBW == 64
    else {
        /* (a 64-bit multiply costs these machines nothing extra) */
        lpc_restore64(x, n, c, shift, order);
    }
    (void)wide;
#else
    else if (wide) {
        lpc_restore64(x, n, c, shift, order);
    } else {
        lpc_restore32(x, n, c, shift, order);
    }
#endif
}

#if FLACOD_FUSED
/* ---------------------------------------------------------- residual and prediction in one loop */

/* On a 64-bit machine the residual's bits and the predictor are two separate chains of
 * dependent operations, and in one loop an out-of-order core runs them side by side.
 *
 * G Rice codes are read from one refill of the cache, with no check between them: a code that
 * runs past the cached bits reads zeros and comes out too long, so the total length is compared
 * with the count of cached bits afterwards, and nothing of a group that fails is kept. (The
 * caller then reads a few residuals through rice_run and comes back.)
 *
 * The predictors: fixed (RFC 9639 9.2.5) as running differences; linear (9.2.6) with a 64-bit
 * sum; and, when the 32-bit sum is exact (lpc_wide), linear with two taps to a multiply:
 * with C = c0 + c1 * 2^32 and R = lo + hi * 2^32, C * R mod 2^64 has c0 * hi + c1 * lo in its
 * upper half and c0 * lo below it. The lower halves of all the pairs add up to less than 2^31
 * in size (the same bound), so 2^31 added to the total keeps them from carrying or borrowing,
 * and the upper half of the total is the sum of the taps. The pair R(t) = x[t-1] + x[t] * 2^32
 * is made once per sample and kept in a short buffer; the newest sample's tap is multiplied on
 * its own so that it does not wait for a pair. */
enum { P_NONE, P_FIXED, P_WIDE, P_PACK };
enum { FUSED_MAX = 256 }; /* samples in one call (the pair buffer's length) */
static inline uint32_t clz64z(uint64_t x)
{
    return x ? clz64(x) : 64u;
}
#define PACK2(lo, hi) ((uint64_t)(int64_t)(lo) + ((uint64_t)(uint32_t)(hi) << 32))

#define FUSED_RICE(m)                                                                              \
    {                                                                                              \
        uint32_t z_ = clz64z(t);                                                                   \
        uint32_t v_ = z_ << k | ((uint32_t)((t << (z_ & 63)) >> krs) & kmask);                     \
        t = (t << k1) << (z_ & 63);                                                                \
        used += z_;                                                                                \
        res[m] = (v_ >> 1) ^ (0u - (v_ & 1));                                                      \
    }
#define WIDE_TAP(j)                                                                                \
    if (order > (j))                                                                               \
        sum += (uint64_t)((int64_t)kf[j] * (int64_t)x[-1 - (j)]);
#define WIDE_DUFF_TAP(j) sum += (uint64_t)((int64_t)kf[j] * (int64_t)x[-1 - (j)]);
#define PAIR_TAP(m)                                                                                \
    if (pairs > (m))                                                                               \
        tot += pc[m] * rp[-2 - 2 * (m)];
#define PAIR_DUFF_TAP(m) tot += pc[m] * rp[-2 - 2 * (m)];
#define PAIR_DUFF(pairs)                                                                           \
    switch (pairs) {                                                                               \
        DUFF_8(PAIR_DUFF_TAP, 15)                                                                  \
    case 8:                                                                                        \
    PAIR_DUFF_TAP(7) FALLTHROUGH case 7:                                                           \
    PAIR_DUFF_TAP(6) FALLTHROUGH case 6:                                                           \
    PAIR_DUFF_TAP(5) FALLTHROUGH case 5:                                                           \
    PAIR_DUFF_TAP(4) FALLTHROUGH case 4:                                                           \
    PAIR_DUFF_TAP(3) FALLTHROUGH case 3:                                                           \
    PAIR_DUFF_TAP(2) FALLTHROUGH case 2:                                                           \
        PAIR_DUFF_TAP(1) FALLTHROUGH default : break;                                              \
    }
#define PAIR_TAPS                                                                                  \
    TAPS_8(PAIR_TAP, 15)                                                                           \
    PAIR_TAP(7) PAIR_TAP(6) PAIR_TAP(5) PAIR_TAP(4) PAIR_TAP(3) PAIR_TAP(2) PAIR_TAP(1)
#define FUSED_PREDICT(r)                                                                           \
    if (kind == P_NONE || (kind == P_FIXED && order == 0))                                         \
        *x++ = (int32_t)(r);                                                                       \
    else if (kind == P_FIXED) {                                                                    \
        if (order > 3) {                                                                           \
            d3 += (r);                                                                             \
            d2 += d3;                                                                              \
        } else if (order > 2)                                                                      \
            d2 += (r);                                                                             \
        if (order > 2)                                                                             \
            d += d2;                                                                               \
        else if (order > 1)                                                                        \
            d += (r);                                                                              \
        if (order > 1)                                                                             \
            a += d;                                                                                \
        else                                                                                       \
            a += (r);                                                                              \
        *x++ = (int32_t)a;                                                                         \
    } else if (kind == P_WIDE) {                                                                   \
        uint64_t sum = 0;                                                                          \
        if (any) {                                                                                 \
            DUFF_TAPS(order, WIDE_DUFF_TAP)                                                        \
        } else {                                                                                   \
            TAPS_FROM_3(WIDE_TAP)                                                                  \
        }                                                                                          \
        if (any || order > 2)                                                                      \
            sum += (uint64_t)((int64_t)kf[2] * (int64_t)s3);                                       \
        if (any || order > 1)                                                                      \
            sum += (uint64_t)((int64_t)kf[1] * (int64_t)s2);                                       \
        sum += (uint64_t)((int64_t)kf[0] * (int64_t)s1);                                           \
        s3 = s2;                                                                                   \
        s2 = s1;                                                                                   \
        s1 = (int32_t)((r) + (uint32_t)((int64_t)sum >> shift));                                   \
        *x++ = s1;                                                                                 \
    } else {                                                                                       \
        uint64_t tot = 0x80000000u;                                                                \
        if (any) {                                                                                 \
            PAIR_DUFF(pairs)                                                                       \
        } else {                                                                                   \
            PAIR_TAPS                                                                              \
        }                                                                                          \
        if (any || pairs > 0)                                                                      \
            tot += pc[0] * r2;                                                                     \
        uint32_t sum = (uint32_t)(tot >> 32) + (uint32_t)kf[0] * (uint32_t)s1;                     \
        int32_t y_ = (int32_t)((r) + (uint32_t)((int32_t)sum >> shift));                           \
        *x++ = y_;                                                                                 \
        uint64_t rn_ = PACK2(s1, y_);                                                              \
        *rp++ = rn_;                                                                               \
        r2 = r1;                                                                                   \
        r1 = rn_;                                                                                  \
        s1 = y_;                                                                                   \
    }

/* As many whole groups of G samples as go the fast way, at most FUSED_MAX: x[0..) are made from
 * the stream and x[-order..-1]. Returns the count. kind, G and (unless `any`, which takes the
 * 64-bit sum with a jump into its list of taps) order are constants where this is inlined.
 * k <= 24. */
INLINE uint32_t fused(Flacod *dec, int32_t *x, uint32_t count, uint32_t k, const int32_t *cf,
                      int shift, const int kind, const uint32_t order, const uint32_t G,
                      const bool any)
{
    bb_t c = dec->cache;
    int b = dec->bits;
    const uint8_t *p = dec->p, *e = dec->end;
    if (count > FUSED_MAX) {
        count = FUSED_MAX;
    }
    if (b >= BBW || count < G || (size_t)(e - p) < 8) {
        return 0;
    }
    const uint8_t *lim = e - 8;
    const uint32_t k1 = k + 1, krs = 63 - k, kmask = (1u << k) - 1, pairs = order / 2;
    int32_t *x0 = x, *end = x + (count - count % G);
    int32_t kf[32], s1 = 0, s2 = 0, s3 = 0;
    uint32_t a = 0, d = 0, d2 = 0, d3 = 0;
    uint64_t pc[16], rb[32 + FUSED_MAX], *rp = rb + 32, r1 = 0, r2 = 0;
    if (kind == P_FIXED && order > 0) {
        a = (uint32_t)x[-1];
        if (order > 1) {
            d = a - (uint32_t)x[-2];
        }
        if (order > 2) {
            d2 = d - ((uint32_t)x[-2] - (uint32_t)x[-3]);
        }
        if (order > 3) {
            d3 = d2 - ((uint32_t)x[-2] - 2 * (uint32_t)x[-3] + (uint32_t)x[-4]);
        }
    }
    if (kind == P_WIDE || kind == P_PACK) {
        for (uint32_t j = 0; j < 32; j++) {
            kf[j] = j < order ? cf[j] : 0;
        }
        s1 = x[-1];
        if (order > 1) {
            s2 = x[-2];
        }
        if (order > 2) {
            s3 = x[-3];
        }
    }
    if (kind == P_PACK) {
        /* pair m holds taps 2m+1 and 2m+2 (a zero past the order); R(t) for t = -2*pairs .. -1,
         * with a zero for the sample before the warm-up that an even order would reach for */
        for (uint32_t m = 0; m < 16; m++) {
            pc[m] = m < pairs ? PACK2(cf[2 * m + 1], 2 * m + 2 < order ? cf[2 * m + 2] : 0) : 0;
        }
        for (uint32_t j = 1; j <= 2 * pairs; j++) {
            rp[-(int)j] = PACK2(j + 1 <= order ? x[-(int)j - 1] : 0, x[-(int)j]);
        }
        if (pairs) {
            r1 = rp[-1];
            r2 = rp[-2];
        }
    }
    while (x < end && p <= lim) {
        bb_t t = c | BE_WORD(p) >> b;
        const uint32_t have = (uint32_t)b | (BBW - 8);
        uint32_t used = G * k1, res[4];
        FUSED_RICE(0)
        if (G > 1) {
            FUSED_RICE(1)
        }
        if (G > 2) {
            FUSED_RICE(2)
        }
        if (G > 3) {
            FUSED_RICE(3)
        }
        if (UNLIKELY(used > have)) {
            break;
        }
        c = t;
        p += 7 - (b >> 3);
        b = (int)(have - used);
        FUSED_PREDICT(res[0])
        if (G > 1) {
            FUSED_PREDICT(res[1])
        }
        if (G > 2) {
            FUSED_PREDICT(res[2])
        }
        if (G > 3) {
            FUSED_PREDICT(res[3])
        }
    }
    c &= ~(~(bb_t)0 >> b);
    dec->cache = c;
    dec->bits = b;
    dec->p = p;
    return (uint32_t)(x - x0);
}

static uint32_t fused_none(Flacod *d, int32_t *x, uint32_t n, uint32_t k, bool big)
{
    return big ? fused(d, x, n, k, 0, 0, P_NONE, 0, 4, false)
               : fused(d, x, n, k, 0, 0, P_NONE, 0, 2, false);
}
#define FIXED_CASE(N)                                                                              \
    case N:                                                                                        \
        return big ? fused(d, x, n, k, 0, 0, P_FIXED, N, 4, false)                                 \
                   : fused(d, x, n, k, 0, 0, P_FIXED, N, 2, false);
static uint32_t fused_fixed(Flacod *d, int32_t *x, uint32_t n, uint32_t k, uint32_t order, bool big)
{
    switch (order) {
        FIXED_CASE(1)
        FIXED_CASE(2) FIXED_CASE(3) FIXED_CASE(4) default : return fused_none(d, x, n, k, big);
    }
}
/* linear. With the 64-bit sum one loop serves every order (a loop for each order measured no
 * faster). With two taps to a multiply, each order up to FLACOD_LPC_UNROLL has a loop of its
 * own for the common short codes (about a fifth faster on x86-64), and one loop serves the rest. */
SCALAR static uint32_t fused_wide(Flacod *d, int32_t *x, uint32_t n, uint32_t k, const int32_t *c,
                                  int shift, uint32_t order, bool big)
{
    return big ? fused(d, x, n, k, c, shift, P_WIDE, order, 4, true)
               : fused(d, x, n, k, c, shift, P_WIDE, order, 2, true);
}
#define PACK4_CASE(N)                                                                              \
    case N:                                                                                        \
        if (N <= FLACOD_LPC_UNROLL)                                                                \
            return fused(d, x, n, k, c, shift, P_PACK, N, 4, false);                               \
        break;
SCALAR static uint32_t fused_pack(Flacod *d, int32_t *x, uint32_t n, uint32_t k, const int32_t *c,
                                  int shift, uint32_t order, bool big)
{
    if (!big) {
        return fused(d, x, n, k, c, shift, P_PACK, order, 2, true);
    }
    switch (order) {
        ORDER_CASES(PACK4_CASE) default : break;
    }
    return fused(d, x, n, k, c, shift, P_PACK, order, 4, true);
}
#endif
/* The residual of a subframe (RFC 9639 9.2.7) and its prediction: s[0..order) are the warm-up
 * samples, s[order..n) are made. c: the linear predictor's coefficients, or null for a fixed
 * predictor of that order. */
static bool residual_pred(Flacod *d, int32_t *s, uint32_t n, uint32_t order, const int32_t *c,
                          int shift, bool wide)
{
    uint32_t method = get(d, 2);
    if (method > 1) {
        return false;
    }
    int pbits = method ? 5 : 4;
    uint32_t escape = method ? 31 : 15;
    uint32_t porder = get(d, 4), parts = 1u << porder;
    if ((n & (parts - 1)) || (n >> porder) < order) {
        return false; /* RFC 9639 9.2.7: whole partitions, the first no shorter than the warm-up */
    }
    uint32_t i = order;
    for (uint32_t p = 0; p < parts; p++) {
        uint32_t end = (p + 1) * (n >> porder);
        uint32_t k = get(d, pbits);
        if (k == escape) {
            int w = (int)get(d, 5);
            for (uint32_t j = i; j < end; j++) {
                s[j] = get_signed(d, w);
            }
#if FLACOD_FUSED
            restore(s + i, end - i, c, order, shift, wide);
#endif
            i = end;
            continue;
        }
#if FLACOD_FUSED
        /* four codes to a refill while four of them usually fit in its 56 bits, else two */
        const bool big = k <= 10;
        while (i < end && k <= 24) {
            uint32_t m;
            if (!c) {
                m = fused_fixed(d, s + i, end - i, k, order, big);
            } else if (wide) {
                m = fused_wide(d, s + i, end - i, k, c, shift, order, big);
            } else {
                m = fused_pack(d, s + i, end - i, k, c, shift, order, big);
            }
            i += m;
            if (m == FUSED_MAX || i == end) {
                continue;
            }
            /* a long code, the end of the caller's buffer or of the partition: a few the slow
             * way */
            m = end - i < 4 ? end - i : 4;
            rice_run(d, s + i, m, k);
            restore(s + i, m, c, order, shift, wide);
            i += m;
        }
        if (i < end) {
            rice_run(d, s + i, end - i, k);
            restore(s + i, end - i, c, order, shift, wide);
            i = end;
        }
#else
        if (end > i) {
            rice_run(d, s + i, end - i, k);
        }
        i = end;
#endif
        if (past_end(d)) {
            return false;
        }
    }
#if !FLACOD_FUSED
    restore(s + order, n - order, c, order, shift, wide);
#endif
    return !past_end(d);
}

/* ------------------------------------------------------------ subframes (9.2) */

static bool subframe(Flacod *d, int32_t *s, uint32_t n, int bps)
{
    if (get(d, 1)) {
        return false; /* padding bit must be 0 */
    }
    uint32_t type = get(d, 6);
    int wasted = 0;
    if (get(d, 1)) {
        wasted = (int)unary(d) + 1; /* 9.2.2 */
    }
    bps -= wasted;
    if (bps < 1 || bps > 32) {
        return false;
    }

    if (type == 0) { /* constant */
        int32_t v = get_signed(d, bps);
        for (uint32_t i = 0; i < n; i++) {
            s[i] = v;
        }
    } else if (type == 1) { /* verbatim */
        for (uint32_t i = 0; i < n; i++) {
            s[i] = get_signed(d, bps);
        }
    } else if (type >= 8 && type <= 12) { /* fixed predictor */
        uint32_t order = type - 8;
        if (order > n) {
            return false;
        }
        for (uint32_t i = 0; i < order; i++) {
            s[i] = get_signed(d, bps);
        }
        if (!residual_pred(d, s, n, order, 0, 0, false)) {
            return false;
        }
    } else if (type >= 32) { /* linear predictor */
        uint32_t order = type - 31;
        if (order > n) {
            return false;
        }
        for (uint32_t i = 0; i < order; i++) {
            s[i] = get_signed(d, bps);
        }
        int precision = (int)get(d, 4) + 1;
        if (precision == 16) {
            return false;
        }
        int shift = get_signed(d, 5);
        if (shift < 0) {
            return false;
        }
        int32_t c[32];
        for (uint32_t j = 0; j < order; j++) {
            c[j] = get_signed(d, precision);
        }
        if (!residual_pred(d, s, n, order, c, shift, lpc_wide(c, order, bps))) {
            return false;
        }
    } else {
        return false; /* reserved type */
    }
    if (wasted) {
        for (uint32_t i = 0; i < n; i++) {
            s[i] = (int32_t)((uint32_t)s[i] << wasted);
        }
    }
    return true;
}

/* The side channel of 32-bit stereo has 33 bits (9.2): samples of 64 bits, a slow path of its
 * own. s holds n int64 (its memory, 8n bytes, is the channel's doubled room); the residual is
 * read into its upper half first, and each sample made in place from the front (sample i is
 * written over residuals that have been used already). */
static int64_t get_s64(Flacod *d, int n) /* n <= 33 */
{
    if (n <= 32) {
        return get_signed(d, n);
    }
    uint64_t v = (uint64_t)get(d, n - 32) << 32;
    v |= get_long(d, 32);
    return (int64_t)(v << (64 - n)) >> (64 - n);
}

COLD static bool subframe33(Flacod *d, int64_t *s, uint32_t n, int bps)
{
    if (get(d, 1)) {
        return false;
    }
    uint32_t type = get(d, 6);
    int wasted = 0;
    if (get(d, 1)) {
        wasted = (int)unary(d) + 1;
    }
    bps -= wasted;
    if (bps < 1 || bps > 33) {
        return false;
    }
    if (type == 0) {
        int64_t v = get_s64(d, bps);
        for (uint32_t i = 0; i < n; i++) {
            s[i] = v;
        }
    } else if (type == 1) {
        for (uint32_t i = 0; i < n; i++) {
            s[i] = get_s64(d, bps);
        }
    } else if ((type >= 8 && type <= 12) || type >= 32) {
        uint32_t order = type >= 32 ? type - 31 : type - 8;
        if (order > n) {
            return false;
        }
        for (uint32_t i = 0; i < order; i++) {
            s[i] = get_s64(d, bps);
        }
        int precision = 0, shift = 0;
        int32_t c[32];
        if (type >= 32) {
            precision = (int)get(d, 4) + 1;
            if (precision == 16) {
                return false;
            }
            shift = get_signed(d, 5);
            if (shift < 0) {
                return false;
            }
            for (uint32_t j = 0; j < order; j++) {
                c[j] = get_signed(d, precision);
            }
        }
        int32_t *r = (int32_t *)(void *)s + n; /* r[i]: the residual of sample i */
        if (!residual(d, r, n, order)) {
            return false;
        }
        /* (unsigned: wrap-around instead of undefined behaviour for a damaged stream) */
#define S(j) ((uint64_t)s[j])
        for (uint32_t i = order; i < n; i++) {
            uint64_t p = 0;
            if (type >= 32) {
                for (uint32_t j = 0; j < order; j++) {
                    p += (uint64_t)(int64_t)c[j] * S(i - 1 - j);
                }
                p = (uint64_t)((int64_t)p >> shift);
            } else if (order == 1) {
                p = S(i - 1);
            } else if (order == 2) {
                p = 2 * S(i - 1) - S(i - 2);
            } else if (order == 3) {
                p = 3 * S(i - 1) - 3 * S(i - 2) + S(i - 3);
            } else if (order == 4) {
                p = 4 * S(i - 1) - 6 * S(i - 2) + 4 * S(i - 3) - S(i - 4);
            }
            s[i] = (int64_t)(p + (uint64_t)(int64_t)r[i]);
        }
#undef S
    } else {
        return false;
    }
    if (wasted) {
        for (uint32_t i = 0; i < n; i++) {
            s[i] = (int64_t)((uint64_t)s[i] << wasted);
        }
    }
    return true;
}

/* ------------------------------------------------------------ frames (9.1) */

static uint32_t crc8_byte(uint32_t c, uint32_t b) /* polynomial x^8 + x^2 + x + 1 (9.1.8) */
{
    c ^= b;
    for (int i = 0; i < 8; i++) {
        c = c & 0x80 ? (c << 1 ^ 0x07) & 0xFF : c << 1;
    }
    return c;
}

#if FLACOD_SEEK
/* A frame header at p (sync code, fields, CRC-8) fitting this stream? Its first sample. p has
 * 16 bytes readable. */
static bool header_at(const Flacod *d, const uint8_t *p, uint64_t *sample)
{
    if (p[0] != 0xFF || (p[1] & 0xFE) != 0xF8) {
        return false;
    }
    uint32_t bs = p[2] >> 4, rc = p[2] & 15, ch = p[3] >> 4, sz = (p[3] >> 1) & 7;
    if (!bs || rc == 15 || ch > 10 || sz == 3 || (p[3] & 1)) {
        return false;
    }
    if ((ch < 8 ? ch + 1 : 2) != d->info.channels) {
        return false;
    }
    uint32_t k = 4, lead = p[k++];
    uint64_t v = lead;
    if (lead & 0x80) {
        uint32_t n = 0;
        while (n < 7 && (lead & (0x80u >> n))) {
            n++;
        }
        if (n < 2) {
            return false;
        }
        v = lead & (0x7Fu >> n);
        for (uint32_t j = 1; j < n; j++) {
            uint32_t c = p[k++];
            if ((c & 0xC0) != 0x80) {
                return false;
            }
            v = v << 6 | (c & 0x3F);
        }
    }
    if (bs == 6) {
        k += 1;
    }
    if (bs == 7) {
        k += 2;
    }
    if (rc == 12) {
        k += 1;
    }
    if (rc == 13 || rc == 14) {
        k += 2;
    }
    uint32_t crc = 0;
    for (uint32_t i = 0; i < k; i++) {
        crc = crc8_byte(crc, p[i]);
    }
    if (crc != p[k]) {
        return false;
    }
    *sample = (p[1] & 1) ? v : v * d->info.max_block;
    return true;
}
#endif

static void decorrelate(int32_t *a, int32_t *b, uint32_t n, uint32_t chan)
{
    if (chan == 8) { /* left, side */
        for (uint32_t i = 0; i < n; i++) {
            b[i] = (int32_t)((uint32_t)a[i] - (uint32_t)b[i]);
        }
    } else if (chan == 9) { /* side, right */
        for (uint32_t i = 0; i < n; i++) {
            a[i] = (int32_t)((uint32_t)a[i] + (uint32_t)b[i]);
        }
    } else if (chan == 10) { /* mid, side */
        for (uint32_t i = 0; i < n; i++) {
            int32_t side = b[i], mid = (int32_t)((uint32_t)a[i] << 1) | (side & 1);
            a[i] = (int32_t)((uint32_t)mid + (uint32_t)side) >> 1;
            b[i] = (int32_t)((uint32_t)mid - (uint32_t)side) >> 1;
        }
    }
}

/* 32-bit stereo: one channel of 32 bits and a side channel of 33, into two of 32 (in place) */
COLD static void decorrelate33(int32_t *a, int32_t *b, uint32_t n, uint32_t chan)
{
    if (chan == 9) { /* side (in a, 64-bit), right */
        int64_t *s = (int64_t *)(void *)a;
        for (uint32_t i = 0; i < n; i++) {
            a[i] = (int32_t)(uint32_t)((uint64_t)s[i] + (uint64_t)(int64_t)b[i]);
        }
        return;
    }
    int64_t *s = (int64_t *)(void *)b; /* side in b */
    for (uint32_t i = 0; i < n; i++) {
        int64_t side = s[i];
        if (chan == 8) {
            b[i] = (int32_t)(uint32_t)((uint64_t)(int64_t)a[i] - (uint64_t)side);
        } else {
            int64_t mid = (int64_t)((uint64_t)(int64_t)a[i] << 1) | (side & 1);
            /* (bits 1..32 of the sum: the low 32 of >> 1) */
            a[i] = (int32_t)(uint32_t)((uint64_t)(mid + side) >> 1);
            b[i] = (int32_t)(uint32_t)((uint64_t)(mid - side) >> 1);
        }
    }
}

/* One frame: its samples per channel, or 0 at the end of the input, or an error */
static long frame(Flacod *d)
{
    /* the sync code (frames are byte aligned) */
    align(d);
    uint32_t b0 = get(d, 8);
    for (;;) {
        if (past_end(d)) {
            return 0;
        }
        uint32_t b1 = get(d, 8);
        if (b0 == 0xFF && (b1 & 0xFE) == 0xF8) {
            b0 = b1;
            break;
        }
        b0 = b1;
    }
    /* the header, every byte into its CRC-8 (and the frame's CRC-16) */
    uint32_t crc8 = crc8_byte(crc8_byte(0, 0xFF), b0), h[16], hn = 0;
    h[hn++] = 0xFF;
    h[hn++] = b0;
#define HBYTE(v) ((v) = get(d, 8), crc8 = crc8_byte(crc8, (v)), h[hn++] = (v))
    uint32_t x, y;
    HBYTE(x);
    uint32_t bs_code = x >> 4, rate_code = x & 15;
    HBYTE(x);
    uint32_t chan = x >> 4, size_code = (x >> 1) & 7;
    if (x & 1 || size_code == 3 || rate_code == 15 || chan > 10 || !bs_code) {
        return FLACOD_ERR_FRAME;
    }
    uint32_t lead;
    HBYTE(lead);
    uint64_t num = lead;
    if (lead & 0x80) { /* 9.1.5: coded like UTF-8, up to 36 bits */
        uint32_t extra = 0;
        while (extra < 7 && (lead & (0x80u >> extra))) {
            extra++;
        }
        if (extra < 2) {
            return FLACOD_ERR_FRAME;
        }
        num = lead & (0x7Fu >> extra);
        for (uint32_t i = 1; i < extra; i++) {
            HBYTE(y);
            if ((y & 0xC0) != 0x80) {
                return FLACOD_ERR_FRAME;
            }
            num = num << 6 | (y & 0x3F);
        }
    }
    uint32_t n;
    if (bs_code == 1) {
        n = 192;
    } else if (bs_code <= 5) {
        n = 576u << (bs_code - 2);
    } else if (bs_code == 6) {
        HBYTE(y);
        n = y + 1;
    } else if (bs_code == 7) {
        HBYTE(x);
        HBYTE(y);
        n = (x << 8 | y) + 1;
    } else {
        n = 256u << (bs_code - 8);
    }
    if (rate_code == 12) {
        HBYTE(y);
    } else if (rate_code == 13 || rate_code == 14) {
        HBYTE(x);
        HBYTE(y);
    }
    uint32_t got_crc8 = get(d, 8);
#undef HBYTE
    if (past_end(d)) {
        return 0;
    }
    if (got_crc8 != crc8) {
        return FLACOD_ERR_FRAME;
    }
    d->sample = (b0 & 1) ? num : num * d->info.max_block;
    static const uint8_t SIZES[8] = { 0, 8, 12, 0, 16, 20, 24, 32 };
    int bps = size_code ? SIZES[size_code] : (int)d->info.bits;
    uint32_t nch = chan < 8 ? chan + 1 : 2;
    if (n > d->info.max_block || nch != d->info.channels || bps > d->info.bits) {
        return FLACOD_ERR_FRAME;
    }
#if FLACOD_CHECKS
    if (d->crc_on) {
        d->crc = (uint16_t)0;
        for (uint32_t i = 0; i < hn; i++) {
            d->crc =
                (uint16_t)(((uint32_t)d->crc << 8 ^ crc16_tab[0][(d->crc >> 8) ^ h[i]]) & 0xFFFF);
        }
        d->crc =
            (uint16_t)(((uint32_t)d->crc << 8 ^ crc16_tab[0][(d->crc >> 8) ^ got_crc8]) & 0xFFFF);
        d->crc_from = pos(d);
        d->tail_n = 0;
        /* bytes of the buffer before this one, still in the cache */
        if (d->crc_from < d->buf_off) {
            uint32_t k = (uint32_t)(d->buf_off - d->crc_from);
            for (uint32_t i = 0; i < k; i++) {
                d->tail[i] = (uint8_t)(d->cache >> (BBW - 8 - 8 * i));
            }
            d->tail_off = d->crc_from;
            d->tail_n = k;
        }
        d->in_frame = true;
    }
#else
    (void)h;
#endif
    for (uint32_t ch = 0; ch < nch; ch++) {
        int side = (chan == 8 && ch == 1) || (chan == 9 && ch == 0) || (chan == 10 && ch == 1);
        bool ok = bps + side > 32 ? subframe33(d, (int64_t *)(void *)d->block[ch], n, 33)
                                  : subframe(d, d->block[ch], n, bps + side);
        if (!ok) {
#if FLACOD_CHECKS
            d->in_frame = false;
#endif
            return past_end(d) ? 0 : FLACOD_ERR_FRAME;
        }
    }
    align(d);
#if FLACOD_CHECKS
    if (d->crc_on) {
        crc_feed(d, pos(d));
        d->in_frame = false;
    }
#endif
    uint32_t crc16 = get(d, 16);
    if (past_end(d)) {
        return 0;
    }
#if FLACOD_CHECKS
    if (d->crc_on && crc16 != d->crc) {
        return FLACOD_ERR_CRC;
    }
#else
    (void)crc16;
#endif
    if (chan >= 8) {
        if (bps == 32) {
            decorrelate33(d->block[0], d->block[1], n, chan);
        } else {
            decorrelate(d->block[0], d->block[1], n, chan);
        }
    }
    d->frame_bits = (uint8_t)bps;
    return (long)n;
}

/* ------------------------------------------------------------ the stream */

long flacod_frame(Flacod *d)
{
    if (!d || !d->started) {
        return FLACOD_ERR_ARG;
    }
    for (;;) {
        long n = frame(d);
        if (n == 0) {
#if FLACOD_CHECKS
            if ((d->flags & FLACOD_MD5) && !d->md5_done) {
                d->md5_done = true;
                static const uint8_t zero[16];
                uint8_t sum[16];
                md5_finish(&d->md5, sum);
                if (memcmp(d->info.md5, zero, 16) && memcmp(sum, d->info.md5, 16)) {
                    return FLACOD_ERR_MD5;
                }
            }
#endif
            return 0;
        }
        if (n < 0) {
            return n;
        }
        for (unsigned c = 0; c < d->info.channels; c++) {
            d->out[c] = d->block[c];
        }
        if (d->seeking) { /* landing after a seek */
            if (d->sample + (uint64_t)n <= d->seek_to) {
                continue;
            }
            d->seeking = false;
            if (d->seek_to > d->sample) {
                uint32_t k = (uint32_t)(d->seek_to - d->sample);
                for (unsigned c = 0; c < d->info.channels; c++) {
                    d->out[c] += k;
                }
                n -= (long)k;
                d->sample = d->seek_to;
            }
        }
#if FLACOD_CHECKS
        if (d->flags & FLACOD_MD5) {
            md5_frame(d, (uint32_t)n);
        }
#endif
        d->next = d->sample + (uint64_t)n;
        return n;
    }
}

size_t flacod_mem(const FlacodInfo *info)
{
    if (!info || !info->channels || info->channels > FLACOD_MAX_CHANNELS || info->bits < 4 ||
        info->bits > 32 || info->max_block < 16) {
        return 0;
    }
    size_t per = (size_t)info->max_block * sizeof(int32_t);
    if (info->bits == 32 && info->channels == 2) {
        per *= 2; /* room for a 33-bit side channel */
    }
    return per * info->channels;
}

int flacod_start(Flacod *d, void *mem, size_t bytes)
{
    if (!d || !mem || !d->info.channels) {
        return FLACOD_ERR_ARG;
    }
    size_t need = flacod_mem(&d->info);
    if (!need) {
        return FLACOD_ERR_FORMAT;
    }
    if (bytes < need || ((uintptr_t)mem & 7)) {
        return FLACOD_ERR_MEM;
    }
    size_t per = need / d->info.channels / sizeof(int32_t);
    for (unsigned c = 0; c < d->info.channels; c++) {
        d->block[c] = d->out[c] = (int32_t *)mem + c * per;
    }
    d->room = d->info.max_block;
    d->started = true;
    d->next = 0;
#if FLACOD_CHECKS
    d->crc_on = (d->flags & FLACOD_CRC) != 0;
    d->md5_done = false;
    memset(&d->md5, 0, sizeof d->md5);
    d->md5.a = 0x67452301;
    d->md5.b = 0xEFCDAB89;
    d->md5.c = 0x98BADCFE;
    d->md5.d = 0x10325476;
#endif
    return FLACOD_OK;
}

/* ------------------------------------------------------------ metadata (8) */

/* whole bytes from the input, with the bit cache empty */
static bool read_bytes(Flacod *d, uint8_t *dst, size_t n)
{
    while (n) {
        if (d->p == d->end && !refill(d)) {
            return false;
        }
        size_t k = (size_t)(d->end - d->p);
        if (k > n) {
            k = n;
        }
        if (dst) {
            memcpy(dst, d->p, k);
            dst += k;
        }
        d->p += k;
        n -= k;
    }
    return true;
}

static int open_common(Flacod *d, unsigned flags, flacod_meta_fn meta)
{
    d->flags = flags;
    uint8_t h[10];
    if (!read_bytes(d, h, 4)) {
        return FLACOD_ERR_FORMAT;
    }
    if (!memcmp(h, "ID3", 3)) { /* an ID3v2 tag before the stream (not FLAC's, but common) */
        if (!read_bytes(d, h + 4, 6)) {
            return FLACOD_ERR_FORMAT;
        }
        uint32_t len = (uint32_t)(h[6] & 127) << 21 | (uint32_t)(h[7] & 127) << 14 |
                       (uint32_t)(h[8] & 127) << 7 | (h[9] & 127);
        if (h[5] & 0x10) {
            len += 10; /* a footer */
        }
        if (!read_bytes(d, 0, len) || !read_bytes(d, h, 4)) {
            return FLACOD_ERR_FORMAT;
        }
    }
    if (memcmp(h, "fLaC", 4)) {
        return FLACOD_ERR_FORMAT;
    }
    bool have_info = false;
    for (bool last = false; !last;) {
        if (!read_bytes(d, h, 4)) {
            return FLACOD_ERR_FORMAT;
        }
        last = h[0] >> 7;
        unsigned type = h[0] & 127;
        uint32_t len = (uint32_t)h[1] << 16 | (uint32_t)h[2] << 8 | h[3];
        if (type == 127) {
            return FLACOD_ERR_FORMAT; /* forbidden (8.1) */
        }
        if (type == 0) { /* STREAMINFO (8.2) */
            uint8_t q[34];
            if (len < 34 || have_info || !read_bytes(d, q, 34)) {
                return FLACOD_ERR_FORMAT;
            }
            FlacodInfo *f = &d->info;
            f->min_block = (uint16_t)(q[0] << 8 | q[1]);
            f->max_block = (uint16_t)(q[2] << 8 | q[3]);
            f->min_frame = (uint32_t)q[4] << 16 | (uint32_t)q[5] << 8 | q[6];
            f->max_frame = (uint32_t)q[7] << 16 | (uint32_t)q[8] << 8 | q[9];
            f->rate = (uint32_t)q[10] << 12 | (uint32_t)q[11] << 4 | q[12] >> 4;
            f->channels = (uint8_t)((q[12] >> 1 & 7) + 1);
            f->bits = (uint8_t)(((q[12] & 1u) << 4 | q[13] >> 4) + 1);
            f->total = (uint64_t)(q[13] & 15) << 32 | (uint32_t)q[14] << 24 |
                       (uint32_t)q[15] << 16 | (uint32_t)q[16] << 8 | q[17];
            memcpy(f->md5, q + 18, 16);
            have_info = true;
            if (meta) {
                meta(d->io.user, 0, len, 0, q, 34);
            }
            len -= 34;
            if (len && !read_bytes(d, 0, len)) {
                return FLACOD_ERR_FORMAT;
            }
            continue;
        }
        if (!have_info) {
            return FLACOD_ERR_FORMAT; /* STREAMINFO comes first */
        }
        for (uint32_t done = 0; done < len;) { /* other blocks: to the caller, in pieces */
            if (d->p == d->end && !refill(d)) {
                return FLACOD_ERR_FORMAT;
            }
            size_t k = (size_t)(d->end - d->p);
            if (k > len - done) {
                k = len - done;
            }
            if (meta) {
                meta(d->io.user, type, len, done, d->p, k);
            }
            d->p += k;
            done += (uint32_t)k;
        }
    }
    if (!have_info || d->info.max_block < 16 || d->info.min_block > d->info.max_block ||
        !d->info.rate || d->info.bits < 4) {
        return FLACOD_ERR_FORMAT;
    }
    d->info.first_frame = at(d);
    return flacod_mem(&d->info) ? FLACOD_OK : FLACOD_ERR_FORMAT;
}

int flacod_open(Flacod *d, const FlacodIo *io, unsigned flags, flacod_meta_fn meta)
{
    if (!d || !io || !io->read) {
        return FLACOD_ERR_ARG;
    }
    memset(d, 0, sizeof *d - sizeof d->rbuf);
    d->io = *io;
    reader_at(d, d->rbuf, d->rbuf, d->rbuf, 0);
    return open_common(d, flags, meta);
}

int flacod_open_mem(Flacod *d, const uint8_t *data, size_t n, unsigned flags, flacod_meta_fn meta,
                    void *user)
{
    if (!d || (!data && n)) {
        return FLACOD_ERR_ARG;
    }
    memset(d, 0, sizeof *d - sizeof d->rbuf);
    d->io.user = user;
    d->io.size = n;
    d->mem_input = true;
    reader_at(d, data, data, data + n, 0);
    return open_common(d, flags, meta);
}

/* ------------------------------------------------------------ seeking */
#if FLACOD_SEEK
/* the first frame header at or after input offset `from` and before `to`: its offset and first
 * sample. Reads through the decoder's buffer (memory input: in place). */
static int find_header(Flacod *d, uint64_t from, uint64_t to, uint64_t *off, uint64_t *sample,
                       bool *found)
{
    *found = false;
    if (d->mem_input) {
        const uint8_t *base = d->buf;
        uint64_t size = d->io.size;
        for (uint64_t o = from; o + 16 <= size && o < to; o++) {
            if (base[o] == 0xFF && header_at(d, base + o, sample)) {
                *off = o;
                *found = true;
                return FLACOD_OK;
            }
        }
        return FLACOD_OK;
    }
    for (uint64_t o = from; o < to;) {
        if (d->io.seek(d->io.user, o)) {
            return FLACOD_ERR_IO;
        }
        size_t got = d->io.read(d->io.user, d->rbuf, sizeof d->rbuf);
        if (got < 16) {
            return FLACOD_OK;
        }
        for (size_t k = 0; k + 16 <= got && o + k < to; k++) {
            if (d->rbuf[k] == 0xFF && header_at(d, d->rbuf + k, sample)) {
                *off = o + k;
                *found = true;
                return FLACOD_OK;
            }
        }
        o += got - 15;
    }
    return FLACOD_OK;
}

int flacod_seek(Flacod *d, uint64_t sample)
{
    if (!d || !d->started) {
        return FLACOD_ERR_ARG;
    }
    if (!d->mem_input && (!d->io.seek || !d->io.size)) {
        return FLACOD_ERR_IO;
    }
    if (d->info.total && sample > d->info.total) {
        return FLACOD_ERR_ARG;
    }
    d->flags &= ~(unsigned)FLACOD_MD5; /* the hash covers the whole stream only */
    uint64_t lo = d->info.first_frame, lo_s = 0, hi = d->io.size;
    /* halve the input by the frame headers' sample numbers until little is left to decode */
    while (hi - lo > 2 * FLACOD_READ_BUF + 64) {
        uint64_t mid = lo + (hi - lo) / 2, off = 0, s = 0;
        bool found;
        int r = find_header(d, mid, hi, &off, &s, &found);
        if (r) {
            return r;
        }
        if (found && s <= sample) {
            lo = off;
            lo_s = s;
        } else {
            hi = mid;
        }
    }
    if (d->mem_input) {
        reader_at(d, d->buf, d->buf + lo, d->buf + d->io.size, 0);
    } else {
        if (d->io.seek(d->io.user, lo)) {
            return FLACOD_ERR_IO;
        }
        reader_at(d, d->rbuf, d->rbuf, d->rbuf, lo);
    }
    d->next = lo_s;
    d->seek_to = sample;
    d->seeking = true;
    return FLACOD_OK;
}
#endif

const char *flacod_version(void)
{
    return FLACOD_VERSION;
}
