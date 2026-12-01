// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

// nce_selftest RUNNER: starts the runner the way the emulator does and runs a few instructions of
// an emulated program through it, checking every stop: supervisor calls (ARM and Thumb), the
// thread register, a fault on memory that is not there, floating point, the end of a slice, and
// what a supervisor call costs end to end. Not part of the app.

#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "core/arm/nce/nce_host.h"

using Core::NCE::Answers;
using Core::NCE::Host;
using Core::NCE::Stop;

namespace {

int failures = 0;
/// A Stop's times are in rounds of the clock the two sides share, whose length the host knows
const Host* clock_host = nullptr;

std::uint64_t Ns(std::uint64_t counts) {
    return static_cast<std::uint64_t>(static_cast<double>(counts) * clock_host->NsPerCount());
}

void Check(bool ok, const char* what) {
    std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) {
        failures++;
    }
}

const char* Reason(std::uint32_t r) {
    switch (r) {
    case NCE_STOP_SVC:
        return "svc";
    case NCE_STOP_PREEMPT:
        return "preempt";
    case NCE_STOP_FAULT:
        return "fault";
    case NCE_STOP_UNDEFINED:
        return "undefined";
    default:
        return "?";
    }
}

void Show(const Stop& s, const NceCore& c) {
    std::printf("  stop %s arg %08X arg2 %08X after %" PRIu64 " ns, pc %08X r0 %08X\n",
                Reason(s.reason), s.arg, s.arg2, Ns(s.elapsed_counts), c.regs[15], c.regs[0]);
}

std::uint64_t Now() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return std::uint64_t(ts.tv_sec) * 1000000000ull + ts.tv_nsec;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::printf("nce_selftest RUNNER\n");
        return 2;
    }
    const std::size_t size = 1 << 20;
    const int fd = static_cast<int>(syscall(SYS_memfd_create, "nce-test", 0));
    ftruncate(fd, size);
    auto* mem = static_cast<std::uint8_t*>(
        mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
    auto put = [&](std::uint32_t offset, std::initializer_list<std::uint32_t> words) {
        for (std::uint32_t w : words) {
            std::memcpy(mem + offset, &w, 4);
            offset += 4;
        }
    };
    // Code page (shown at 0x00100000), data page (0x00200000)
    put(0x000, {0xE3A0002A,   // mov r0, #42
                0xEE1D5F70,   // mrc p15, 0, r5, c13, c0, 3
                0xEF000032,   // svc 0x32
                0xE2800001,   // add r0, r0, #1
                0xE3A01602,   // mov r1, #0x00200000
                0xE5810000,   // str r0, [r1]
                0xE2813A01,   // add r3, r1, #0x1000
                0xE5932000,   // ldr r2, [r3]          (nothing there: a fault)
                0xEF000033,   // svc 0x33
                0xE2844001,   // add r4, r4, #1
                0xEAFFFFFD}); // b .-4
    put(0x100, {0xEF000001,   // svc 1
                0xEAFFFFFD}); // b .-4
    put(0x200, {0xEE310B02,   // vadd.f64 d0, d1, d2
                0xEF000002}); // svc 2
    const std::uint16_t thumb[] = {0x2007, 0xDF09, 0xE7FE}; // movs r0,#7; svc 9; b .
    std::memcpy(mem + 0x300, thumb, sizeof(thumb));
    put(0x400, {0xEF000010,   // svc 0x10   (through a stub from the second time on)
                0xE2855001,   // add r5, r5, #1
                0xEAFFFFFC}); // b .-8
    put(0x500, {0xEF000037,   // svc 0x37   (GetThreadId: answered in the runner where it can)
                0xEF000011,   // svc 0x11
                0xEAFFFFFC}); // b .-8
    put(0x700, {0xEE070FBA,   // mcr p15, 0, r0, c7, c10, 5   (a memory barrier, the ARMv6 way)
                0xE2866001,   // add r6, r6, #1
                0xEAFFFFFC}); // b .-8
    put(0x800, {0xE5810000,   // str r0, [r1]
                0xE2800001,   // add r0, r0, #1
                0xE5A10004,   // str r0, [r1, #4]!
                0xE4C10001,   // strb r0, [r1], #1
                0xEF000013,   // svc 0x13
                0xEAFFFFF9}); // b .-20
    put(0x900, {0xE5910000,   // ldr r0, [r1]
                0xE5D12001,   // ldrb r2, [r1, #1]
                0xE5810008,   // str r0, [r1, #8]
                0xEF000014,   // svc 0x14
                0xEAFFFFFA}); // b .-16
    put(0xA00, {0xE3500001,   // cmp r0, #1
                0x81200A76,   // bkpthi #0xA6
                0xE2855001,   // add r5, r5, #1
                0xEF000015,   // svc 0x15
                0xEAFFFFFA}); // b .-16
    put(0x600, {0xEF000037,   // svc 0x37
                0xE3A01902,   // mov r1, #0x8000
                0xE38114FF,   // orr r1, r1, #0xFF000000
                0xE38118FF,   // orr r1, r1, #0x00FF0000   (r1 = 0xFFFF8000, the calling thread)
                0xEAFFFFFA}); // b .-16

    Host::Options options;
    options.runner_path = argv[1];
    options.backing_fd = fd;
    options.backing_size = size;
    options.num_cores = 2;
    options.spin_us = 400;
    // (the test's backing stands for main memory in its first 64 pages; the table of stores to
    // hand over is at its middle)
    options.guard_offset = 0x80000;
    options.guard_pages = 64;
    // (and the table of the cells that are the emulator's only in part behind it)
    options.edge_offset = 0x90000;
    options.fcram_offset = 0;
    options.fcram_size = 64 * 4096;
    options.new_linear_address = 0x00400000;
    options.new_linear_size = 64 * 4096;
    options.rest_rounds = argc > 2 ? static_cast<std::uint32_t>(std::atoi(argv[2])) : 20000;
    std::printf("the runner waits for an event %u times before sleeping\n", options.rest_rounds);
    std::string error;
    const std::uint64_t t0 = Now();
    auto host = Host::Start(options, error);
    if (!host) {
        std::printf("start: %s\n", error.c_str());
        return 1;
    }
    std::printf("runner ready in %" PRIu64 " us, features %08X\n", (Now() - t0) / 1000,
                host->Features());
    clock_host = host.get();
    std::printf("a round of the clock takes %.2f ns\n", host->NsPerCount());
    {
        // What a read of the host's timer costs this (64-bit) process: the processor does it in
        // a few nanoseconds, unless the kernel is set to do it in its stead
        const int reads = 200000;
        const std::uint64_t first = Host::TimerNow();
        std::uint64_t last = first;
        for (int i = 0; i < reads; i++) {
            last = Host::TimerNow();
        }
        const std::uint64_t wall0 = Now();
        for (int i = 0; i < reads; i++) {
            (void)Now();
        }
        std::printf("a read of the timer costs this process %.0f ns, the system's clock %.0f ns\n",
                    double(last - first) * host->TimerNsPerCount() / reads,
                    double(Now() - wall0) / reads);
    }
    host->Map(0x00100000, 0, 0x1000, false);
    host->Map(0x00200000, 0x1000, 0x1000, true);
    Check(host->Flush(), "maps");

    NceCore& c = host->Core(0);
    c.regs[15] = 0x00100000;
    c.regs[13] = 0x00200800;
    c.cpsr = 0x10;
    c.tpidr_uro = 0x1FF82000;
    std::printf("ARM code:\n");
    Stop s = host->Run(0, 5'000'000);
    Show(s, c);
    Check(s.reason == NCE_STOP_SVC && s.arg == 0x32, "svc 0x32");
    Check(c.regs[0] == 42 && c.regs[15] == 0x0010000C, "r0 and pc after it");
    Check(c.regs[5] == 0x1FF82000, "thread register read by the program");
    {
        // What the runner's waiting costs: a read of the timer, and its rest for a command
        // (the runner rests now, for as long as it was told to at the start)
        // (it counts its waits when the next run comes)
        const std::uint32_t rests = host->RunnerRests();
        usleep(10'000);
        c.regs[0] = 100;
        s = host->Run(0, 5'000'000);
        std::printf("  the runner reads the timer in %u ns; at rest it waited for an event %u "
                    "times in 10 ms\n",
                    host->RunnerCounterReadNs(), host->RunnerRests() - rests);
        Check(host->RunnerRests() - rests < 2000, "its rest waits");
    }

    Show(s, c);
    Check(s.reason == NCE_STOP_FAULT && s.arg == 0x00201000 && c.regs[15] == 0x0010001C,
          "fault at the load, not run");
    std::uint32_t written = 0;
    std::memcpy(&written, mem + 0x1000, 4);
    Check(written == 101, "the store before it reached the shared memory");

    c.regs[2] = 0x77;
    c.regs[15] += 4;
    s = host->Run(0, 5'000'000);
    Show(s, c);
    Check(s.reason == NCE_STOP_SVC && s.arg == 0x33 && c.regs[2] == 0x77, "svc 0x33");

    c.regs[4] = 0;
    s = host->Run(0, 2'000'000);
    Show(s, c);
    Check(s.reason == NCE_STOP_PREEMPT, "slice ended by the emulator");
    std::printf("  loop: %u iterations in %" PRIu64 " ns = %.2f per ns (2 instructions each)\n",
                c.regs[4], Ns(s.elapsed_counts), double(c.regs[4]) / double(Ns(s.elapsed_counts)));
    std::printf("  the runner's processor: %.2f GHz as it measured\n", host->RunnerSpeed());

    std::printf("floating point:\n");
    double a = 1.25, b = 2.5;
    std::memcpy(&c.vfp[1], &a, 8);
    std::memcpy(&c.vfp[2], &b, 8);
    c.regs[15] = 0x00100200;
    s = host->Run(0, 5'000'000);
    double sum = 0;
    std::memcpy(&sum, &c.vfp[0], 8);
    Show(s, c);
    Check(s.reason == NCE_STOP_SVC && s.arg == 2 && sum == 3.75, "vadd.f64 d0 = 3.75");

    std::printf("Thumb:\n");
    c.regs[15] = 0x00100300;
    c.cpsr = 0x30;
    s = host->Run(0, 5'000'000);
    Show(s, c);
    Check(s.reason == NCE_STOP_SVC && s.arg == 9 && c.regs[0] == 7 && c.regs[15] == 0x00100304 &&
              (c.cpsr & 0x20),
          "svc 9 in Thumb");

    std::printf("second core:\n");
    NceCore& d = host->Core(1);
    d.regs[15] = 0x00100100;
    d.regs[13] = 0x00200F00;
    d.cpsr = 0x10;
    s = host->Run(1, 5'000'000);
    Show(s, d);
    Check(s.reason == NCE_STOP_SVC && s.arg == 1, "svc 1 on core 1");

    std::printf("supervisor calls end to end:\n");
    const int rounds = 20000;
    const std::uint64_t b0 = Now();
    int ok = 0;
    std::uint64_t guest = 0;
    for (int i = 0; i < rounds; i++) {
        s = host->Run(1, 5'000'000);
        ok += s.reason == NCE_STOP_SVC;
        guest += Ns(s.guest_counts);
    }
    const std::uint64_t b1 = Now();
    Check(ok == rounds, "all were supervisor calls");
    std::printf("  %.2f us per call (stop, hand-over, run again), of which %.2f us counted as "
                "the program's\n",
                double(b1 - b0) / rounds / 1000.0, double(guest) / rounds / 1000.0);

    std::printf("supervisor calls through a stub:\n");
    {
        NceCore& e = host->Core(0);
        for (int i = 0; i < 13; i++) {
            e.regs[i] = 0x1000u + i;
        }
        e.regs[13] = 0x00200800;
        e.regs[14] = 0x12345678;
        e.regs[15] = 0x00100400;
        e.cpsr = 0x60000010; // Z and C
        const double marker = -7.5;
        std::memcpy(&e.vfp[3], &marker, 8);
        const std::uint32_t stubs_before = e.stub_calls;
        bool regs_kept = true;
        for (int round = 0; round < 6; round++) {
            s = host->Run(0, 5'000'000);
            for (int i = 0; i < 13; i++) {
                const std::uint32_t want = i == 5 ? 0x1005u + round : 0x1000u + i;
                regs_kept &= e.regs[i] == want;
            }
            double d3 = 0;
            std::memcpy(&d3, &e.vfp[3], 8);
            regs_kept &= s.reason == NCE_STOP_SVC && s.arg == 0x10 && e.regs[15] == 0x00100404 &&
                         e.regs[13] == 0x00200800 && e.regs[14] == 0x12345678 &&
                         (e.cpsr & 0xF0000020) == 0x60000000 && d3 == marker;
        }
        Show(s, e);
        Check(regs_kept, "registers, flags and d3 kept across six calls");
        Check(e.sites_patched > 0 && e.stub_calls - stubs_before >= 5,
              "the calls after the first came through the stub");
        std::printf("  sites patched %u, calls through stubs %u\n", e.sites_patched,
                    e.stub_calls - stubs_before);
        for (int pass = 0; pass < 3; pass++) {
            const std::uint64_t wait0 = e.resume_wait_sum;
            std::uint64_t guest_ns = 0, slow_wait = 0;
            const std::uint64_t c0 = Now();
            for (int i = 0; i < rounds; i++) {
                const std::uint64_t before = e.resume_wait_sum;
                s = host->Run(0, 5'000'000);
                guest_ns += Ns(s.guest_counts);
                slow_wait += Ns(e.resume_wait_sum - before) > 10'000;
            }
            std::printf("  %.2f us per call through the stub: command to running %.2f us (%" PRIu64
                        " over 10 us), counted as the program's %.2f us; a round of the clock "
                        "%.2f ns\n",
                        double(Now() - c0) / rounds / 1000.0,
                        double(Ns(e.resume_wait_sum - wait0)) / rounds / 1000.0, slow_wait,
                        double(guest_ns) / rounds / 1000.0, host->NsPerCount());
        }
        // The same through a signal: a call in Thumb code is never patched
        e.regs[13] = 0x00200800;
        std::uint64_t guest_ns = 0;
        const std::uint64_t wait0 = e.resume_wait_sum;
        const std::uint64_t c0 = Now();
        for (int i = 0; i < 2000; i++) {
            e.regs[15] = 0x00100300;
            e.cpsr = 0x30;
            s = host->Run(0, 5'000'000);
            guest_ns += Ns(s.guest_counts);
        }
        std::printf("  %.2f us per call through a signal: command to running %.2f us, counted as "
                    "the program's %.2f us\n",
                    double(Now() - c0) / 2000 / 1000.0,
                    double(Ns(e.resume_wait_sum - wait0)) / 2000 / 1000.0,
                    double(guest_ns) / 2000 / 1000.0);
        e.cpsr = 0x10;
    }

    std::printf("two cores taking turns through stubs:\n");
    {
        // Both run the stub loop at 0x400 (r5 counts), each from its own registers; each resumes
        // from its stub's wait after the other ran
        NceCore& a = host->Core(0);
        NceCore& b = host->Core(1);
        for (int i = 0; i < 13; i++) {
            a.regs[i] = 0xA000u + i;
            b.regs[i] = 0xB000u + i;
        }
        a.regs[13] = 0x00200800;
        b.regs[13] = 0x00200F00;
        a.regs[15] = b.regs[15] = 0x00100400;
        a.cpsr = b.cpsr = 0x10;
        bool kept = true;
        for (int round = 0; round < 8; round++) {
            const Stop sa = host->Run(0, 5'000'000);
            const Stop sb = host->Run(1, 5'000'000);
            kept &= sa.reason == NCE_STOP_SVC && sb.reason == NCE_STOP_SVC;
            for (int i = 0; i < 13; i++) {
                if (i == 5) {
                    continue;
                }
                kept &= a.regs[i] == 0xA000u + i && b.regs[i] == 0xB000u + i;
            }
            kept &= a.regs[13] == 0x00200800 && b.regs[13] == 0x00200F00;
        }
        std::printf("  r5: core 0 %X, core 1 %X\n", a.regs[5], b.regs[5]);
        Check(kept && a.regs[5] == 0xA005u + 7 && b.regs[5] == 0xB005u + 7,
              "each core's registers stayed its own");
    }

    std::printf("a core stopped by a signal and one stopped in a stub, taking turns:\n");
    {
        NceCore& a = host->Core(0);
        NceCore& b = host->Core(1);
        for (int i = 0; i < 13; i++) {
            a.regs[i] = 0xC000u + i;
            b.regs[i] = 0xD000u + i;
        }
        a.regs[13] = 0x00200800;
        b.regs[13] = 0x00200F00;
        a.tpidr_uro = 0x1FF82000;
        b.tpidr_uro = 0x1FF83000;
        b.regs[15] = 0x00100400;
        b.cpsr = 0x10;
        bool kept = true;
        for (int round = 0; round < 8; round++) {
            a.regs[15] = 0x00100300; // Thumb: movs r0, #7; svc 9 (always a signal)
            a.cpsr = 0x30;
            a.regs[0] = 0xC000u;
            const Stop sa = host->Run(0, 5'000'000);
            const Stop sb = host->Run(1, 5'000'000);
            kept &= sa.reason == NCE_STOP_SVC && sa.arg == 9 && !sa.via_stub && a.regs[0] == 7;
            kept &= sb.reason == NCE_STOP_SVC && sb.arg == 0x10 && sb.via_stub;
            for (int i = 1; i < 13; i++) {
                if (i == 5) {
                    continue;
                }
                kept &= a.regs[i] == 0xC000u + i && b.regs[i] == 0xD000u + i;
            }
            kept &= a.regs[13] == 0x00200800 && b.regs[13] == 0x00200F00;
        }
        Check(kept && a.regs[5] == 0xC005u && b.regs[5] == 0xD005u + 7,
              "each core's registers stayed its own");
        // The thread register follows the core that runs
        a.regs[15] = 0x00100000;
        a.cpsr = 0x10;
        const Stop sa = host->Run(0, 5'000'000);
        Check(sa.reason == NCE_STOP_SVC && sa.arg == 0x32 && a.regs[5] == 0x1FF82000,
              "the thread register is the running core's");
    }

    std::printf("the id of a thread by its handle, answered in the runner:\n");
    {
        NceCore& e = host->Core(0);
        e.regs[13] = 0x00200800;
        e.cpsr = 0x10;
        Answers answers;
        answers.current_thread_id = 5;
        // (twice: the second call comes through its stub)
        for (int round = 0; round < 2; round++) {
            e.regs[15] = 0x00100500;
            e.regs[1] = 0x00018123;
            s = host->Run(0, 5'000'000, answers);
        }
        Check(s.reason == NCE_STOP_SVC && s.arg == 0x37, "not known: a stop");
        host->NoteThreadHandle(1, 0x00018123, 77);
        answers.thread_handles_usable = host->ThreadHandlesOf(1);
        // (both calls through their stubs by now: the answer keeps every other register)
        for (int round = 0; round < 2; round++) {
            for (int i = 2; i < 13; i++) {
                e.regs[i] = 0xE000u + i;
            }
            e.regs[14] = 0xABCDEF01;
            e.regs[15] = 0x00100500;
            e.regs[1] = 0x00018123;
            e.cpsr = 0x90000010; // N and V
            const double marker = 6.25;
            std::memcpy(&e.vfp[5], &marker, 8);
            std::memcpy(&e.vfp[20], &marker, 8);
            const std::uint32_t cycles = e.answered_cycles;
            s = host->Run(0, 5'000'000, answers);
            bool kept = e.regs[13] == 0x00200800 && e.regs[14] == 0xABCDEF01 &&
                        (e.cpsr & 0xF0000000) == 0x90000000;
            for (int i = 2; i < 13; i++) {
                kept &= e.regs[i] == 0xE000u + i;
            }
            double d5 = 0, d20 = 0;
            std::memcpy(&d5, &e.vfp[5], 8);
            std::memcpy(&d20, &e.vfp[20], 8);
            kept &= d5 == marker && d20 == marker;
            if (round == 1) {
                Show(s, e);
                Check(s.reason == NCE_STOP_SVC && s.arg == 0x11 && e.regs[0] == 0 &&
                          e.regs[1] == 77 && e.regs[15] == 0x00100508 &&
                          s.answered_cycles - cycles == 677 + 150 && s.via_stub,
                      "known: answered, the next call is the stop");
                Check(kept, "registers, flags, d5 and d20 kept across the answered call");
            }
        }
        e.regs[15] = 0x00100500;
        e.regs[1] = 0xFFFF8000;
        s = host->Run(0, 5'000'000, answers);
        Check(s.reason == NCE_STOP_SVC && s.arg == 0x11 && e.regs[1] == 5, "the current thread's");
        host->NoteThreadHandle(2, 0, 0);
        answers.thread_handles_usable = host->ThreadHandlesOf(2);
        e.regs[15] = 0x00100500;
        e.regs[1] = 0x00018123;
        s = host->Run(0, 5'000'000, answers);
        Check(s.reason == NCE_STOP_SVC && s.arg == 0x37, "another owner's handles: a stop again");
    }

    std::printf("a loop of nothing but answered calls, ended by the emulator:\n");
    {
        NceCore& e = host->Core(0);
        e.regs[13] = 0x00200800;
        e.cpsr = 0x10;
        Answers answers;
        answers.current_thread_id = 5;
        bool ended = true;
        std::uint64_t longest = 0;
        std::uint32_t answered = 0, by_call = 0, late = 0;
        std::uint64_t ran = 0;
        // (the first run meets the call through a signal, which patches it)
        for (int round = 0; round < 200; round++) {
            e.regs[15] = 0x00100600;
            e.regs[1] = 0xFFFF8000;
            const std::uint32_t before = e.answered_calls;
            s = host->Run(0, 300'000, answers);
            ended &= s.reason == NCE_STOP_PREEMPT || (s.reason == NCE_STOP_SVC && s.arg == 0x37);
            by_call += s.reason == NCE_STOP_SVC;
            longest = std::max(longest, Ns(s.elapsed_counts));
            late += Ns(s.elapsed_counts) > 1'000'000;
            if (round > 0 && Ns(s.elapsed_counts) <= 1'000'000) {
                answered += e.answered_calls - before;
                ran += Ns(s.guest_counts);
            }
        }
        // (Started from a shell, the test's two busy threads are held back by the system for up
        // to a second now and then: one such run is not the hand-over's doing)
        Check(ended && late <= 1, "every run ended near its time");
        std::printf("  200 runs of 300 us: longest %" PRIu64 " us, %u over 1 ms, %u ended by a call "
                    "handed over; %.0f ns per answered call\n",
                    longest / 1000, late, by_call, answered ? double(ran) / answered : 0.0);
    }

    std::printf("a memory barrier written the ARMv6 way, and replaced by the ARMv7 one:\n");
    {
        NceCore& e = host->Core(0);
        e.regs[13] = 0x00200800;
        e.cpsr = 0x10;
        double per_ns[2]{};
        for (int pass = 0; pass < 2; pass++) {
            if (pass == 1) {
                host->Replace(0x00100700, 0xEE070FBA, 0xF57FF05F);
                Check(host->Flush(), "replacement taken");
            }
            e.regs[15] = 0x00100700;
            e.regs[0] = 0;
            e.regs[6] = 0;
            s = host->Run(0, 2'000'000);
            per_ns[pass] = double(e.regs[6]) / double(Ns(s.elapsed_counts));
            std::printf("  %s: %u barriers in %" PRIu64 " us, %.0f ns each\n",
                        pass == 0 ? "as the program has it" : "replaced", e.regs[6],
                        Ns(s.elapsed_counts) / 1000,
                        e.regs[6] ? double(Ns(s.elapsed_counts)) / e.regs[6] : 0.0);
            Check(s.reason == NCE_STOP_PREEMPT && e.regs[6] > 0, "the loop ran and was ended");
        }
        Check(host->WordsReplaced() == 1, "one word replaced");
        std::uint32_t in_backing = 0;
        std::memcpy(&in_backing, mem + 0x700, 4);
        Check(in_backing == 0xEE070FBA, "the emulator's memory still has the program's word");
        std::printf("  %.1f times as fast\n", per_ns[0] > 0 ? per_ns[1] / per_ns[0] : 0.0);
    }

    std::printf("hand-over latency after a pause between runs (cores 0 and 1 in turn):\n");
    {
        NceCore& e0 = host->Core(0);
        NceCore& e1 = host->Core(1);
        e0.regs[15] = e1.regs[15] = 0x00100400;
        e0.regs[13] = 0x00200800;
        e1.regs[13] = 0x00200F00;
        e0.cpsr = e1.cpsr = 0x10;
        for (const int pause_us : {0, 200, 1000, 3000, 10000, 30000}) {
            const std::uint64_t wait0 = e0.resume_wait_sum + e1.resume_wait_sum;
            const std::uint32_t resumes0 = e0.resumes + e1.resumes;
            std::uint64_t worst = 0;
            const int n = pause_us >= 10000 ? 40 : 100;
            for (int i = 0; i < n; i++) {
                if (pause_us) {
                    usleep(pause_us);
                }
                NceCore& e = (i & 1) ? e1 : e0;
                const std::uint64_t before = e.resume_wait_sum;
                host->Run(i & 1, 5'000'000);
                worst = std::max(worst, e.resume_wait_sum - before);
            }
            const double wait_us =
                double(Ns(e0.resume_wait_sum + e1.resume_wait_sum - wait0)) / 1000.0 /
                std::max<std::uint32_t>(1, e0.resumes + e1.resumes - resumes0);
            std::printf("  pause %5d us: command to running %.2f us (longest %.1f)\n", pause_us,
                        wait_us, double(Ns(worst)) / 1000.0);
        }
    }

    std::printf("stores into a page shown readable only:\n");
    {
        // The page at 0x00300000 (the backing's page 4) is the emulator's to watch: mapped
        // readable only. The table at 0x80000 says which of its cells a store has to be handed
        // over for (none to begin with).
        auto* const table = reinterpret_cast<std::uint64_t*>(mem + 0x80000);
        const auto word_at = [&](std::uint32_t offset) {
            std::uint32_t value = 0;
            std::memcpy(&value, mem + offset, 4);
            return value;
        };
        host->Map(0x00300000, 0x4000, 0x1000, false);
        Check(host->Flush(), "page mapped readable only");
        NceCore& e = host->Core(0);
        const auto start = [&](std::uint32_t address, std::uint32_t value) {
            for (int i = 2; i < 13; i++) {
                e.regs[i] = 0x5000u + i;
            }
            e.regs[0] = value;
            e.regs[1] = address;
            e.regs[13] = 0x00200800;
            e.regs[14] = 0x0BADF00D;
            e.regs[15] = 0x00100800;
            e.cpsr = 0x80000010; // N
        };
        const auto kept = [&]() {
            bool same = e.regs[13] == 0x00200800 && e.regs[14] == 0x0BADF00D &&
                        (e.cpsr & 0xF0000000) == 0x80000000;
            for (int i = 2; i < 13; i++) {
                same &= e.regs[i] == 0x5000u + i;
            }
            return same;
        };
        // The first time each of the three stores faults; the test does the emulator's part
        start(0x00300010, 0x11223344);
        int faults = 0;
        for (int step = 0; step < 6; step++) {
            s = host->Run(0, 5'000'000);
            if (s.reason != NCE_STOP_FAULT) {
                break;
            }
            faults++;
            if (e.regs[15] == 0x00100800) {
                std::memcpy(mem + 0x4000 + (e.regs[1] & 0xFFF), &e.regs[0], 4);
            } else if (e.regs[15] == 0x00100808) {
                e.regs[1] += 4;
                std::memcpy(mem + 0x4000 + (e.regs[1] & 0xFFF), &e.regs[0], 4);
            } else {
                mem[0x4000 + (e.regs[1] & 0xFFF)] = static_cast<std::uint8_t>(e.regs[0]);
                e.regs[1] += 1;
            }
            e.regs[15] += 4;
        }
        Show(s, e);
        Check(faults == 3 && s.reason == NCE_STOP_SVC && s.arg == 0x13, "three faults, then the call");
        Check(word_at(0x4010) == 0x11223344 && e.regs[1] == 0x00300015, "the test's own stores");
        const auto usage0 = host->GetUsage();
        Check(usage0.store_sites == 3, "the three stores come through stubs from now on");

        // Now the runner makes them itself: nobody's business by the table
        start(0x00300020, 0xA0B0C0D0);
        s = host->Run(0, 5'000'000);
        Show(s, e);
        auto usage = host->GetUsage();
        Check(s.reason == NCE_STOP_SVC && s.arg == 0x13 && word_at(0x4020) == 0xA0B0C0D0 &&
                  word_at(0x4024) == 0xA0B0C0D1 && e.regs[1] == 0x00300025 &&
                  e.regs[0] == 0xA0B0C0D1,
              "stores made in the runner, the address written back");
        Check(kept(), "the other registers and the flags kept");
        Check(usage.stores_beside - usage0.stores_beside == 3 && usage.stores_handed == 0,
              "counted as made beside what is kept");

        // A cell the emulator keeps: handed over as the fault it would have been
        table[8] = 1; // the page's first 64 bytes, for stores
        start(0x00300020, 0x01020304);
        s = host->Run(0, 5'000'000);
        Show(s, e);
        usage = host->GetUsage();
        Check(s.reason == NCE_STOP_FAULT && s.arg == 0x00300020 && e.regs[15] == 0x00100800 &&
                  s.via_stub && word_at(0x4020) == 0xA0B0C0D0 && e.regs[0] == 0x01020304,
              "a store into a kept cell is handed over, not made");
        Check(kept() && usage.stores_handed == 1, "registers as they were, counted");
        // (the cells behind it are free: the store at 0x40 of the page is the runner's again)
        start(0x00300040, 0x0A0B0C0D);
        s = host->Run(0, 5'000'000);
        Check(s.reason == NCE_STOP_SVC && word_at(0x4040) == 0x0A0B0C0D, "the next cell is free");
        table[8] = 0;

        // The same stores into plain memory
        start(0x00200100, 0x55667788);
        s = host->Run(0, 5'000'000);
        const auto usage2 = host->GetUsage();
        Check(s.reason == NCE_STOP_SVC && word_at(0x1100) == 0x55667788 &&
                  word_at(0x1104) == 0x55667789 && e.regs[1] == 0x00200105 && kept(),
              "and into plain memory");
        // (made by the instructions themselves, in front of their stubs: nothing is counted)
        Check(usage2.stores_plain == usage.stores_plain && usage2.stores_handed == usage.stores_handed,
              "by the instructions themselves, without the helper");

        // What a round costs: three stores and a call handed over
        const int rounds2 = 20000;
        const std::uint64_t t1 = Now();
        for (int i = 0; i < rounds2; i++) {
            e.regs[1] = 0x00300080;
            e.regs[15] = 0x00100800;
            s = host->Run(0, 5'000'000);
        }
        std::printf("  %.2f us a round of three such stores and a call (a call alone: see above)\n",
                    double(Now() - t1) / rounds2 / 1000.0);
        host->Unmap(0x00300000, 0x1000);
        Check(host->Flush(), "page unmapped");
    }

    std::printf("loads and stores on a page that is not shown at all:\n");
    {
        // Main memory shows at 0x00400000 as far as the runner is told, and nothing is mapped
        // there: the page at 0x00404000 is the backing's page 4, whose cells the table has
        auto* const table = reinterpret_cast<std::uint64_t*>(mem + 0x80000);
        NceCore& e = host->Core(0);
        const auto start = [&](std::uint32_t address) {
            for (int i = 0; i < 13; i++) {
                e.regs[i] = 0x6000u + i;
            }
            e.regs[1] = address;
            e.regs[13] = 0x00200800;
            e.regs[14] = 0x0BADF00D;
            e.regs[15] = 0x00100900;
            e.cpsr = 0x40000010; // Z
        };
        const std::uint32_t first = 0xCAFE1234;
        std::memcpy(mem + 0x4110, &first, 4);
        // The first time each of the three faults; the test does the emulator's part
        start(0x00404110);
        int faults = 0;
        for (int step = 0; step < 6; step++) {
            s = host->Run(0, 5'000'000);
            if (s.reason != NCE_STOP_FAULT) {
                break;
            }
            faults++;
            if (e.regs[15] == 0x00100900) {
                std::memcpy(&e.regs[0], mem + 0x4000 + (e.regs[1] & 0xFFF), 4);
            } else if (e.regs[15] == 0x00100904) {
                e.regs[2] = mem[0x4000 + (e.regs[1] & 0xFFF) + 1];
            } else {
                std::memcpy(mem + 0x4000 + (e.regs[1] & 0xFFF) + 8, &e.regs[0], 4);
            }
            e.regs[15] += 4;
        }
        Show(s, e);
        Check(faults == 3 && s.reason == NCE_STOP_SVC && s.arg == 0x14 && e.regs[0] == first,
              "three faults, then the call");
        const auto usage0 = host->GetUsage();

        // Now the runner makes them itself
        const std::uint32_t second = 0x8899AABB;
        std::memcpy(mem + 0x4120, &second, 4);
        start(0x00404120);
        s = host->Run(0, 5'000'000);
        Show(s, e);
        std::uint32_t stored = 0;
        std::memcpy(&stored, mem + 0x4128, 4);
        auto usage = host->GetUsage();
        bool same = e.regs[13] == 0x00200800 && e.regs[14] == 0x0BADF00D &&
                    (e.cpsr & 0xF0000000) == 0x40000000 && e.regs[1] == 0x00404120;
        for (int i = 3; i < 13; i++) {
            same &= e.regs[i] == 0x6000u + i;
        }
        Check(s.reason == NCE_STOP_SVC && s.arg == 0x14 && e.regs[0] == second &&
                  e.regs[2] == 0xAA && stored == second,
              "a word and a byte loaded and a word stored by the runner");
        Check(same, "the other registers and the flags kept");
        Check(usage.loads_beside - usage0.loads_beside == 2 &&
                  usage.stores_beside - usage0.stores_beside == 1,
              "counted as two loads and a store beside what is kept");

        // A cell a read of which is the emulator's
        table[9] = 1 << 4; // bytes 0x100 to 0x13F of the page
        start(0x00404120);
        s = host->Run(0, 5'000'000);
        Show(s, e);
        Check(s.reason == NCE_STOP_FAULT && s.arg == 0x00404120 && e.regs[15] == 0x00100900 &&
                  s.via_stub && e.regs[0] == 0x6000,
              "a load from a kept cell is handed over, not made");

        // The same cell kept only in part, its last 16 bytes (0x130 to 0x13F of the page), for
        // loads and for stores: what the program does in front of them is the runner's
        const std::uint32_t cell = 4 * 64 + 4;
        auto* const edge =
            reinterpret_cast<std::uint64_t*>(mem + 0x90000) + 5 * NCE_EDGE_HASH(cell);
        edge[3] = edge[4] = 0xFFFFull << 48;
        edge[0] = cell + 1;
        table[8] = 1 << 4;
        const std::uint32_t third = 0x0D0C0B0A;
        std::memcpy(mem + 0x4120, &third, 4);
        usage = host->GetUsage();
        start(0x00404120);
        s = host->Run(0, 5'000'000);
        Show(s, e);
        std::memcpy(&stored, mem + 0x4128, 4);
        const auto usage3 = host->GetUsage();
        Check(s.reason == NCE_STOP_SVC && s.arg == 0x14 && e.regs[0] == third &&
                  e.regs[2] == 0x0B && stored == third &&
                  usage3.loads_beside - usage.loads_beside == 2 &&
                  usage3.stores_beside - usage.stores_beside == 1,
              "beside the bytes kept of a cell: made by the runner");
        // (eight bytes on, the store of the third instruction goes into them)
        start(0x00404128);
        s = host->Run(0, 5'000'000);
        Show(s, e);
        Check(s.reason == NCE_STOP_FAULT && s.arg == 0x00404130 && e.regs[15] == 0x00100908 &&
                  s.via_stub,
              "a store into the bytes kept of it is handed over");
        // (and a cell the table names without a slot is the emulator's altogether)
        edge[0] = 0;
        start(0x00404120);
        s = host->Run(0, 5'000'000);
        Check(s.reason == NCE_STOP_FAULT && s.arg == 0x00404120 && e.regs[15] == 0x00100900,
              "without a slot the whole cell is kept");
        edge[3] = edge[4] = 0;
        table[8] = 0;
        table[9] = 0;
    }

    std::printf("a breakpoint with a condition:\n");
    {
        NceCore& e = host->Core(0);
        e.regs[13] = 0x00200800;
        e.cpsr = 0x10;
        // The condition does not hold: nothing happens, the first time (a trap the runner takes
        // and patches) and after
        for (int round = 0; round < 3; round++) {
            e.regs[0] = 1;
            e.regs[5] = 0;
            e.regs[15] = 0x00100A00;
            s = host->Run(0, 5'000'000);
            Check(s.reason == NCE_STOP_SVC && s.arg == 0x15 && e.regs[5] == 1,
                  round == 0 ? "left out where the condition does not hold"
                             : "and again, without a trap");
        }
        // It holds: the breakpoint it is
        e.regs[0] = 5;
        e.regs[5] = 0;
        e.regs[15] = 0x00100A00;
        s = host->Run(0, 5'000'000);
        Show(s, e);
        Check(s.reason == NCE_STOP_UNDEFINED && s.arg == 0x81200A76 && e.regs[15] == 0x00100A04 &&
                  e.regs[5] == 0,
              "taken where it holds, at its own address");
    }

    std::printf("unmap and run into it:\n");
    host->Unmap(0x00200000, 0x1000);
    host->Flush();
    c.regs[15] = 0x00100010;
    c.cpsr = 0x10;
    s = host->Run(0, 5'000'000);
    Show(s, c);
    Check(s.reason == NCE_STOP_FAULT && s.arg == 0x00200000, "store into the unmapped page");

    std::printf("%s (%d failed)\n", failures ? "FAILED" : "ALL OK", failures);
    host.reset();
    return failures ? 1 : 0;
}
