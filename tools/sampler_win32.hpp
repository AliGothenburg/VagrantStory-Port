#pragma once
// Profiling builds only (VSPORT_PROFILE, Windows): a sampling profiler. A background thread stops
// the given thread about once a millisecond, notes where it is, and lets it go on; at the end the
// addresses are turned into function names (needs the .pdb next to the exe) and the busiest are
// printed. Used by vs_host --headless to see where the time goes.
#if defined(VSPORT_PROFILE) && defined(_WIN32)

#include "vsport/types.hpp"

#include <windows.h>
#include <mmsystem.h>
#include <dbghelp.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#pragma comment(lib, "dbghelp.lib")

namespace vsport {

class SamplingProfiler {
public:
    SamplingProfiler() {
        HANDLE self = GetCurrentThread();
        DuplicateHandle(GetCurrentProcess(), self, GetCurrentProcess(), &target_, THREAD_ALL_ACCESS, FALSE, 0);
        th_ = std::thread([this] {
            timeBeginPeriod(1);
            while (!stop_.load()) {
                if (SuspendThread(target_) != static_cast<DWORD>(-1)) {
                    CONTEXT c{};
                    c.ContextFlags = CONTEXT_CONTROL;
                    if (GetThreadContext(target_, &c)) ++hits_[c.Rip];
                    ResumeThread(target_);
                    ++samples_;
                }
                Sleep(1);
            }
            timeEndPeriod(1);
        });
    }
    ~SamplingProfiler() {
        stop_.store(true);
        if (th_.joinable()) th_.join();
        report();
        CloseHandle(target_);
    }

private:
    void report() {
        HANDLE proc = GetCurrentProcess();
        SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES);
        SymInitialize(proc, nullptr, TRUE);
        std::unordered_map<std::string, u64> by_fn, by_line;
        for (const auto& [addr, n] : hits_) {
            alignas(SYMBOL_INFO) char buf[sizeof(SYMBOL_INFO) + 256]{};
            auto* sym = reinterpret_cast<SYMBOL_INFO*>(buf);
            sym->SizeOfStruct = sizeof(SYMBOL_INFO);
            sym->MaxNameLen = 255;
            DWORD64 disp = 0;
            by_fn[SymFromAddr(proc, addr, &disp, sym) ? std::string(sym->Name) : std::string("?")] += n;
            IMAGEHLP_LINE64 line{};
            line.SizeOfStruct = sizeof(line);
            DWORD ldisp = 0;
            if (SymGetLineFromAddr64(proc, addr, &ldisp, &line)) {
                std::string file = line.FileName;
                const auto slash = file.find_last_of("\\/");
                if (slash != std::string::npos) file = file.substr(slash + 1);
                by_line[file + ":" + std::to_string(line.LineNumber)] += n;
            }
        }
        SymCleanup(proc);
        std::vector<std::pair<std::string, u64>> lines(by_line.begin(), by_line.end());
        std::sort(lines.begin(), lines.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
        for (std::size_t i = 0; i < lines.size() && i < 30; ++i)
            std::printf("[sampler line] %5.1f%%  %s\n", 100.0 * static_cast<double>(lines[i].second) / static_cast<double>(std::max<u64>(1, samples_)), lines[i].first.c_str());
        std::vector<std::pair<std::string, u64>> v(by_fn.begin(), by_fn.end());
        std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
        std::printf("[sampler] %llu samples\n", static_cast<unsigned long long>(samples_));
        for (std::size_t i = 0; i < v.size() && i < 25; ++i)
            std::printf("[sampler] %5.1f%%  %s\n", 100.0 * static_cast<double>(v[i].second) / static_cast<double>(std::max<u64>(1, samples_)), v[i].first.c_str());
    }

    HANDLE target_ = nullptr;
    std::thread th_;
    std::atomic<bool> stop_{false};
    std::unordered_map<DWORD64, u64> hits_;
    u64 samples_ = 0;
};

} // namespace vsport

#endif
