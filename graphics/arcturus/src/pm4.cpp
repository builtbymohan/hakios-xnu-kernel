#include "arcturus-engine/pm4.hpp"
#include "arcturus-engine/a6xx.hpp"

#include <algorithm>
#include <cassert>
#include <cstring>

namespace arcturus::engine::a6xx {
static uint32_t gActiveChipId = kChipId;
static bool gIsA7xx = false;
uint32_t activeChipId() { return gActiveChipId; }
bool isA7xx() { return gIsA7xx; }
void setActiveChipId(uint32_t chip) {
    gActiveChipId = chip != 0 ? chip : kChipId;
    gIsA7xx = (gActiveChipId >> 24) == 0x43;
}
}  // namespace arcturus::engine::a6xx

namespace arcturus::engine::pm4 {

namespace {
// Map A6XX register offset to A7XX offset; return 0xffffffffu to drop A6XX-only regs.
uint32_t mapRegA7xx(uint32_t r) {
    switch (r) {
    // Removed on A7XX
    case 0xb997: case 0xb998: case 0xb9d0: case 0xbe04: case 0xbb11:
    case 0xbe00: case 0xbe01:
    case 0x8a00: case 0x8a10: case 0x8a20: case 0x8a30:
    case 0xb605:
    case 0x9107: case 0x9210: case 0x9211:
        return 0xffffffffu;
    // Moved on A7XX (Mesa 25.0.7 a6xx.xml)
    case 0xb982: return 0xa9c7; // HLSQ_CONTROL_1_REG
    case 0xb983: return 0xa9c8; // HLSQ_CONTROL_2_REG
    case 0xb984: return 0xa9c9; // HLSQ_CONTROL_3_REG
    case 0xb985: return 0xa9ca; // HLSQ_CONTROL_4_REG
    case 0xb986: return 0xa9cb; // HLSQ_CONTROL_5_REG
    case 0xb987: return 0xa9cd; // HLSQ_CS_CNTL
    case 0xb999: return 0xa9dc; // HLSQ_CS_KERNEL_GROUP_X
    case 0xb99a: return 0xa9dd; // HLSQ_CS_KERNEL_GROUP_Y
    case 0xb99b: return 0xa9de; // HLSQ_CS_KERNEL_GROUP_Z
    case 0xb990: return 0xa9d4; // HLSQ_CS_NDRANGE_0
    case 0xb991: return 0xa9d5; // HLSQ_CS_NDRANGE_1
    case 0xb992: return 0xa9d6; // HLSQ_CS_NDRANGE_2
    case 0xb993: return 0xa9d7; // HLSQ_CS_NDRANGE_3
    case 0xb994: return 0xa9d8; // HLSQ_CS_NDRANGE_4
    case 0xb995: return 0xa9d9; // HLSQ_CS_NDRANGE_5
    case 0xb996: return 0xa9da; // HLSQ_CS_NDRANGE_6
    case 0xb802: return 0xa867; // HLSQ_DS_CNTL
    case 0xbb10: return 0xab03; // HLSQ_FS_CNTL
    case 0xb980: return 0xa9c6; // HLSQ_FS_CNTL_0
    case 0xb803: return 0xa898; // HLSQ_GS_CNTL
    case 0xb801: return 0xa83f; // HLSQ_HS_CNTL
    case 0xbb08: return 0xab1f; // HLSQ_INVALIDATE_CMD
    case 0xb800: return 0xa827; // HLSQ_VS_CNTL
    case 0x9981: return 0x9809; // PC_POLYGON_MODE
    case 0x9980: return 0x9107; // PC_RASTER_CNTL
    case 0xacc0: return 0xa9bf; // SP_2D_DST_FORMAT
    case 0xb4c2: return 0xb2c2; // SP_PS_2D_SRC
    case 0xb4c3: return 0xb2c3; // SP_PS_2D_SRC_HI
    case 0xb4ca: return 0xb2ca; // SP_PS_2D_SRC_FLAGS
    case 0xb4cb: return 0xb2cb; // SP_PS_2D_SRC_FLAGS_HI
    case 0xb4cc: return 0xb2cc; // SP_PS_2D_SRC_FLAGS_PITCH
    case 0xb4c0: return 0xb2c0; // SP_PS_2D_SRC_INFO
    case 0xb4c4: return 0xb2c4; // SP_PS_2D_SRC_PITCH
    case 0xb4c1: return 0xb2c1; // SP_PS_2D_SRC_SIZE
    case 0xb4d1: return 0xab21; // SP_WINDOW_OFFSET
    case 0xa9f2: return 0xa9f8; // SP_CS_IBO lo (after 8 bindless bases on A7XX/A8XX, not 5 as on A6XX)
    case 0xa9f3: return 0xa9f9; // SP_CS_IBO hi
    default: return r;
    }
}
}  // namespace

Header decode(uint32_t word) {
    Header h;
    switch (word >> 28) {
    case 4:
        h.count = word & 0x7f;
        h.reg = (word >> 8) & 0x3ffff;
        if (((word >> 7) & 1) == oddParity(h.count) && ((word >> 27) & 1) == oddParity(h.reg)) {
            h.kind = Header::kRegisters;
        }
        break;
    case 7:
        h.count = word & 0x3fff;
        h.opcode = (word >> 16) & 0x7f;
        if (((word >> 15) & 1) == oddParity(h.count) && ((word >> 23) & 1) == oddParity(h.opcode)) {
            h.kind = Header::kCommand;
        }
        break;
    default:
        break;
    }
    return h;
}

std::vector<std::pair<uint32_t, uint32_t>> ibRuns(const std::vector<uint32_t>& words, uint32_t max) {
    std::vector<std::pair<uint32_t, uint32_t>> runs;
    uint32_t start = 0;
    for (size_t i = 0; i < words.size();) {
        const size_t next = i + 1 + decode(words[i]).count;   // (a packet is at most 1 + kMaxType7Count words, far below MAX)
        if (next - start > max) {
            runs.emplace_back(start, uint32_t(i - start));
            start = uint32_t(i);
        }
        i = next;
    }
    if (start < words.size()) runs.emplace_back(start, uint32_t(words.size() - start));
    return runs;
}

void Stream::command(uint32_t opcode, uint32_t count) {
    assert(count <= kMaxType7Count);
    ready();
    words_.push_back(type7(opcode, count));
}

// (the words appended by hand: a draw's state is some hundred short register packets built and taken apart again by
// appendGrouped, and push_back then a range insert for each was a sixth of what encoding a draw cost)
// a header and its words at the end: room made once, the words copied in without being zeroed first (a resize's
// zeroes, then the copy over them, were a draw call's __bzero, smp2)
static inline void append(std::vector<uint32_t>& words, uint32_t header, const uint32_t* values, size_t n) {
    const size_t at = words.size();
    if (__builtin_expect(at + 1 + n > words.capacity(), 0)) words.reserve(std::max<size_t>(512, std::max(2 * words.capacity(), at + 1 + n)));
    words.push_back(header);
    if (n == 1) {
        words.push_back(values[0]);
    } else if (n == 2) {
        words.push_back(values[0]);
        words.push_back(values[1]);
    } else if (n != 0) {
        words.insert(words.end(), values, values + n);
    }
}

void Stream::registers(uint32_t reg, const uint32_t* values, uint32_t count) {
    // more than a header can count goes as several packets, each starting where the one before stopped
    ready();
    if (__builtin_expect(a6xx::isA7xx(), 0)) {
        uint32_t i = 0;
        while (i < count) {
            uint32_t mapped = mapRegA7xx(reg + i);
            if (mapped == 0xffffffffu) {
                ++i;
                continue;
            }
            uint32_t start = i;
            uint32_t run = 1;
            while (i + run < count && run < kMaxType4Count && mapRegA7xx(reg + i + run) == mapped + run) {
                ++run;
            }
            // Fix A7XX bitfield layout changes on individual registers
            uint32_t tmp[kMaxType4Count];
            bool patched = false;
            for (uint32_t k = 0; k < run; ++k) {
                uint32_t origReg = reg + start + k;
                uint32_t val = values[start + k];
                if (origReg == 0x8801) { // RB_RENDER_CNTL: drop CCUSINGLECACHELINESIZE (bits 3..5)
                    val &= ~0x38u;
                    patched = true;
                } else if (origReg == 0xbb08 && val == 0x000fffffu) { // HLSQ_INVALIDATE_CMD -> A7XX_SP_UPDATE_CNTL (0xab1f)
                    // A7XX uses 8-bit CS_BINDLESS [16:9] and GFX_BINDLESS [24:17] (a6xx.xml.h:15234).
                    val = 0x01fffeffu;
                    patched = true;
                } else if (origReg == 0x8872 && (val & 0x7u) != 0) { // A7XX_RB_DEPTH_BUFFER_INFO: TILE6_3 (bits 5..6)
                    val = (val & ~0x60u) | (3u << 5);
                    patched = true;
                } else if (origReg == 0x8881 && (val & 0x1u) != 0) { // A7XX_RB_STENCIL_INFO: TILE6_3 (bits 2..3)
                    val = (val & ~0x0cu) | (3u << 2);
                    patched = true;
                }
                tmp[k] = val;
            }
            append(words_, type4(mapped, run), patched ? tmp : (values + start), run);
            // Mirror A7XX duplicate control registers when written
            for (uint32_t k = 0; k < run; ++k) {
                uint32_t origReg = reg + start + k;
                uint32_t v = patched ? tmp[k] : values[start + k];
                if (origReg == 0x880e) { // RB_DITHER_CNTL -> A7XX_SP_DITHER_CNTL
                    append(words_, type4(0xa9acu, 1), &v, 1);
                } else if (origReg == 0x9b00) { // PC_PRIMITIVE_CNTL_0 -> A7XX_VPC_PRIMITIVE_CNTL_0
                    append(words_, type4(0x9109u, 1), &v, 1);
                }
            }
            i += run;
        }
        return;
    }
    while (count > 0) {
        uint32_t n = count < kMaxType4Count ? count : kMaxType4Count;
        append(words_, type4(reg, n), values, n);
        reg += n;
        values += n;
        count -= n;
    }
}

void Stream::nop(uint32_t words) {
    command(kNop, words);
    words_.insert(words_.end(), words, 0u);
}

void Stream::waitForIdle() { command(kWaitForIdle, 0); }
void Stream::waitMemWrites() { command(kWaitMemWrites, 0); }
void Stream::waitForMe() { command(kWaitForMe, 0); }

void Stream::memWrite(uint64_t a, const uint32_t* values, uint32_t count) {
    while (count > 0) {
        uint32_t n = count < kMaxType7Count - 2 ? count : kMaxType7Count - 2;
        command(kMemWrite, 2 + n);
        address(a);
        words_.insert(words_.end(), values, values + n);
        a += 4ull * n;
        values += n;
        count -= n;
    }
}

void Stream::memcpy(uint64_t destination, uint64_t source, uint32_t words) {
    command(kMemcpy, 5);
    words_.push_back(words);
    address(source);
    address(destination);
}

void Stream::indirect(uint64_t a, uint32_t words) {
    command(kIndirectBuffer, 3);
    address(a);
    words_.push_back(words);
}

void Stream::packet(uint32_t opcode, const uint32_t* words, uint32_t count) {
    assert(count <= kMaxType7Count);
    ready();
    if (__builtin_expect(a6xx::isA7xx(), 0)) {
        if (opcode == 0x46 && count >= 1) {
            // CP_EVENT_WRITE -> CP_EVENT_WRITE7 (same opcode 0x46)
            // On A7XX, the *_TS flushes are gone and the 4-word form only writes when WRITE_ENABLED (bit 27) is set.
            // Emit the A7XX clean/resolve as a 1-word event first, then signal with 4-word CACHE_CLEAN (49) | (1<<27)
            // (or RB_DONE_TS | (1<<27)) per Mesa 25.0.7 fd_gpu_events<A7XX> and ios-garnet.
            uint32_t ev = words[0] & 0xffu;
            if (count == 4) {
                uint32_t signal = 49u; // A7XX_CACHE_CLEAN
                uint32_t pre = 0u;
                if (ev == 29u) pre = 33u;      // PC_CCU_FLUSH_COLOR_TS -> A7XX_CCU_CLEAN_COLOR
                else if (ev == 28u) pre = 32u; // PC_CCU_FLUSH_DEPTH_TS -> A7XX_CCU_CLEAN_DEPTH
                else if (ev == 26u) pre = 26u; // PC_CCU_RESOLVE_TS -> A7XX_CCU_RESOLVE_CLEAN
                else if (ev == 22u) signal = 22u; // RB_DONE_TS
                if (pre != 0u) {
                    append(words_, type7(opcode, 1), &pre, 1);
                }
                uint32_t w[4] = {signal | (1u << 27), words[1], words[2], words[3]};
                append(words_, type7(opcode, 4), w, 4);
                return;
            }
            uint32_t w[8];
            uint32_t n = count < 8 ? count : 8;
            for (uint32_t i = 0; i < n; ++i) w[i] = words[i];
            if (ev == 49u) {
                // On A7xx (UniXNU/NativeMetal), CACHE_INVALIDATE7 (51) discards dirty L2 UCHE lines
                // unless CACHE_CLEAN (49) + CP_WAIT_MEM_WRITES (0x12) precedes it.
                const uint32_t clean = 49u;
                append(words_, type7(opcode, 1), &clean, 1);
                append(words_, type7(0x12u, 0), nullptr, 0);
                ev = 51u;      // CACHE_INVALIDATE -> A7XX_CACHE_INVALIDATE7
            }
            else if (ev == 4u) ev = 49u;  // CACHE_FLUSH_TS -> A7XX_CACHE_CLEAN
            else if (ev == 28u) ev = 32u; // PC_CCU_FLUSH_DEPTH_TS -> A7XX_CCU_CLEAN_DEPTH
            else if (ev == 29u) ev = 33u; // PC_CCU_FLUSH_COLOR_TS -> A7XX_CCU_CLEAN_COLOR
            w[0] = ev;
            append(words_, type7(opcode, count), w, count);
            return;
        }
        if (opcode == 0x14 && count == 4) {
            // CP_WAIT_MEM_GTE -> CP_WAIT_REG_MEM (WRITE_GE=5 | POLL_MEMORY=1<<4)
            uint32_t w[6] = {(5u) | (1u << 4), words[1], words[2], words[3], 0xffffffffu, 16u};
            append(words_, type7(0x3cu, 6), w, 6);
            return;
        }
    }
    append(words_, type7(opcode, count), words, count);
}

}  // namespace arcturus::engine::pm4
