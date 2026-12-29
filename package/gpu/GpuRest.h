// SPDX-License-Identifier: BSD-2-Clause-Patent
// The graphics off for a sleep, and back: the registers' part. The graphics' own controller (GMU) keeps a request for the memory's speed and the chip's
// main supply for as long as it runs, so a sleeping tablet cannot rest its memory while it does. Here it lies down (PREPARE_SLUMBER), is held in reset, and
// its power sequencer (RSCC) goes to sleep, which takes its requests back. The block's base supply (CX), its address tables and the firmware that the secure
// world checked stay. After the Lenovo Y700 Gen 5 port (BaldurGpuPower.h: which parts stay) and the OPPO Pad Mini port (Opd2515GpuProbe.cpp: gpuPark), both
// BSD-2-Clause-Patent; the order and the registers are facts from Linux (a6xx_gmu.c: a6xx_gmu_shutdown, a6xx_rpmh_stop, a6xx_rpmh_start).
//
// No IOKit in here, so that tests/gpurest.cpp can walk it. Io: rd(at), wr(at, value) in the controller's window (physical 0x03d6a000), rscc(at) in the
// sequencer's (0x03d50000), wait(us), slumber(): the message, true when it was answered.
#pragma once
#include <stdint.h>

namespace gpu_rest {
enum : uint32_t {
    kPowerState = 0x143b0, kFalBit = 0x143c0, kFalNextBit = 0x143c4, kKeepAlive = 0x1430c, kReset = 0x14000, kCounter = 0x14100, kHostClr = 0x14644, kHostMsk = 0x1464c,
    kAoClr = 0x24c10, kAoMsk = 0x24c18, kRsccAsk = 0x24c1c, kRsccAnswer = 0x24c20, kBusy = 0x24c30, kFence = 0x24c40, kFenceClr = 0x24c50,
    kRsccStatus = 0x010, kRsccRuns = 0x404,
    kGpuBusy = 1u << 23, kGxBusy = 1u << 30, kRsccSleeps = 1u << 16, kRsccWake = 1u << 1
};
struct Report {
    const char *step; uint32_t word, state, before;              // what went wrong first (null: nothing), the word there; the controller's own power state afterwards and before
    bool no(const char *what, uint32_t at) { if (!step) { step = what; word = at; } return false; }
};

template <typename Io> bool until(Io &io, bool rscc, uint32_t at, uint32_t mask, uint32_t want, unsigned us, uint32_t &word) {
    for (unsigned waited = 0;; waited += 50) {
        word = rscc ? io.rscc(at) : io.rd(at);
        if ((word & mask) == want) return true;
        if (waited >= us) return false;
        io.wait(50);
    }
}
// False: the graphics still work on something, and nothing was touched.
template <typename Io> bool quiet(Io &io, Report &r) {
    uint32_t word = 0;
    r = {};
    return until(io, false, kBusy, kGpuBusy, 0, 100000, word) || r.no("still busy", word);
}
// The two halts of the graphics' way to the memory: bit 0 of the first answer, bit 1 of the second. All ones: nobody answered.
inline bool drained(const uint32_t answer[2]) { return answer[0] != ~0u && answer[1] != ~0u && (answer[0] & 1) && (answer[1] & 2); }
// The sequencer to sleep: with it the last request goes. Also the first part of another try, from any state.
template <typename Io> bool still(Io &io, Report &r) {
    io.wr(kAoMsk, ~0u);
    io.wr(kHostMsk, ~0u);
    io.wr(kReset, 1);
    io.wr(kRsccAsk, 1);
    uint32_t word = 0;
    const bool good = until(io, true, kRsccStatus, kRsccSleeps, kRsccSleeps, 10000, word) && word != ~0u;
    io.wr(kRsccAsk, 0);
    return good || r.no("sequencer does not sleep", word);
}
// True: it went the clean way, and only then its requests are known to be gone. Either way the controller is held afterwards and only wake() and
// the firmware's start bring it back.
template <typename Io> bool down(Io &io, Report &r) {
    uint32_t word = 0;
    r = {};
    r.before = io.rd(kPowerState);
    io.wr(kCounter, 0);
    if (!io.slumber()) { r.no("slumber not answered", io.rd(kBusy)); io.wr(kKeepAlive, 0); io.wr(kFenceClr, 7); }
    io.wr(kFence, 0);
    io.wr(kFalNextBit, 1);
    if (!until(io, false, kBusy, kGxBusy, 0, 100000, word)) r.no("core stays busy", word);
    r.state = io.rd(kPowerState);
    (void)still(io, r);
    return !r.step;
}
// Ready for the controller's firmware, as at the first start.
template <typename Io> bool wake(Io &io, Report &r) {
    uint32_t word = 0;
    r = {};
    io.wr(kAoClr, ~0u);
    io.wr(kHostClr, ~0u);
    io.wr(kFalNextBit, 1);
    io.wr(kFalBit, 1);
    io.wr(kRsccAsk, kRsccWake);
    if (!until(io, false, kRsccAnswer, kRsccWake, kRsccWake, 10000, word)) r.no("sequencer does not wake", word);
    else if (!until(io, true, kRsccRuns, ~0u, 0, 10000, word)) r.no("sequencer does not end", word);
    io.wr(kRsccAsk, 0);
    return !r.step;
}
}   // namespace gpu_rest
