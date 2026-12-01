// GAME-SPECIFIC (GTA VI), Windows: the native call tracer (docs/PHONE_LOGGER.md).
//
// Each selected native handler gets a MinHook detour to a 17-byte stub (vi_native_trace.h WriteStub)
// that loads the hook's index into edx and jumps to Dispatch. Dispatch copies the arguments and the
// memory behind pointer-like arguments, calls the original handler, reads the return cells and the
// pointed-to memory again (out parameters), and logs the call if this native has not logged the same
// caller + arguments + result before. The game's own calls go through the same path as a plugin's,
// so the log shows which script program and code offset made each call.
//
// Optional: a detour on ntdll!NtCreateFile logs every file the process opens for writing (where the
// game saves photos, under whatever host runs it).
#include "games/gta6/vi_native_trace_win.h"

#include "core/native_context.h"
#include "games/gta6/vi_native_trace.h"
#include "games/gta6/vi_script.h"

#include <MinHook.h>
#include <windows.h>

#include <atomic>
#include <cwctype>
#include <unordered_set>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

namespace shvi::gta6::trace {
namespace {

constexpr std::uint32_t kMaxArgs = 24, kMaxRet = 8, kMaxPtr = 8, kPtrMax = 128;

struct Hook {
    std::string name;
    std::uint32_t rva = 0;
    rage::ViNativeHandler original = nullptr;
    Dedupe dedupe;
    std::uint64_t lastSummaryCalls = 0;
};

struct State {
    std::FILE* out = nullptr;
    SRWLOCK lock = SRWLOCK_INIT;
    Config cfg;
    InstallContext ctx;
    std::vector<std::unique_ptr<Hook>> hooks;  // fixed after Install
    ULONGLONG lastSummary = 0;
    std::atomic<std::uint64_t> lines{0};
};
State g;

struct Lock {
    Lock() { AcquireSRWLockExclusive(&g.lock); }
    ~Lock() { ReleaseSRWLockExclusive(&g.lock); }
};

void Stamp(char* buf, std::size_t n) {
    SYSTEMTIME st;
    GetLocalTime(&st);
    std::snprintf(buf, n, "%02u:%02u:%02u.%03u", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
}

// Everything Dispatch reads, in plain storage: the SEH helpers below must not own C++ objects.
struct Capture {
    std::uint32_t argc = 0, retc = 0;
    std::uint64_t args[kMaxArgs] = {};
    std::uint64_t* retPtr = nullptr;
    std::uint64_t ret[kMaxRet] = {};
    std::uint32_t ptrCount = 0;
    std::uint8_t ptrArg[kMaxPtr] = {};
    std::uint32_t ptrLen[kMaxPtr] = {};
    std::uint32_t ptrLenAfter[kMaxPtr] = {};
    std::uint8_t before[kMaxPtr][kPtrMax];
    std::uint8_t after[kMaxPtr][kPtrMax];
    std::uint32_t program = 0, pc = 0;
    bool haveProgram = false, havePc = false, plugin = false;
};

bool SehCopy(void* dst, std::uintptr_t src, std::size_t n) {
    __try {
        std::memcpy(dst, reinterpret_cast<const void*>(src), n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Is p inside committed, readable memory? Most pointer-like cells are really hashes or counts, so ask
// VirtualQuery instead of taking a fault on each; the last readable region is cached per thread.
bool Readable(std::uintptr_t p) {
    thread_local std::uintptr_t lo = 0, hi = 0, badLo = 0, badHi = 0;  // last readable / unreadable region
    if (p >= lo && p < hi) return true;
    if (p >= badLo && p < badHi) return false;
    MEMORY_BASIC_INFORMATION m{};
    if (!VirtualQuery(reinterpret_cast<const void*>(p), &m, sizeof(m))) return false;
    constexpr DWORD kReadable = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ |
                                PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    auto base = reinterpret_cast<std::uintptr_t>(m.BaseAddress);
    if (m.State != MEM_COMMIT || !(m.Protect & kReadable) || (m.Protect & (PAGE_GUARD | PAGE_NOACCESS))) {
        badLo = base;
        badHi = base + m.RegionSize;
        return false;
    }
    lo = base;
    hi = base + m.RegionSize;
    return true;
}

// Up to n bytes at p, stopping at the end of p's page when the full read faults. Returns bytes read.
std::uint32_t ReadUpTo(std::uint8_t* dst, std::uintptr_t p, std::uint32_t n) {
    if (!Readable(p)) return 0;
    if (SehCopy(dst, p, n)) return n;
    std::uintptr_t pageEnd = (p | 0xFFF) + 1;
    std::uint32_t k = static_cast<std::uint32_t>(pageEnd - p);
    if (k < n && k >= 8 && SehCopy(dst, p, k)) return k;
    return 0;
}

bool SehReadContext(const rage::ViNativeContext* c, Capture* cap) {
    __try {
        cap->argc = c->argCount;
        cap->retc = c->retCount;
        cap->retPtr = c->ret;
        std::uint32_t n = cap->argc < kMaxArgs ? cap->argc : kMaxArgs;
        if (n && c->args) std::memcpy(cap->args, c->args, 8u * n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SehReadCaller(std::uintptr_t thread, Capture* cap) {
    __try {
        gta6::script::ThreadView tv(thread);
        if (!tv.LooksValid()) return false;
        std::uintptr_t prog = tv.CurrentProgram();
        if (prog) {
            cap->program = gta6::script::ProgramView(prog).NameHash();
            cap->haveProgram = true;
        }
        auto pc = tv.CurrentPcOffset();
        if (pc) {
            cap->pc = *pc;
            cap->havePc = true;
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void CaptureBefore(const rage::ViNativeContext* c, Capture* cap) {
    if (!SehReadContext(c, cap)) return;
    std::uint32_t n = cap->argc < kMaxArgs ? cap->argc : kMaxArgs;
    for (std::uint32_t i = 0; i < n && cap->ptrCount < kMaxPtr; ++i) {
        if (!LooksLikePointer(cap->args[i])) continue;
        std::uint32_t k = cap->ptrCount;
        std::uint32_t got = ReadUpTo(cap->before[k], cap->args[i], g.cfg.ptrBytes);
        if (!got) continue;
        cap->ptrArg[k] = static_cast<std::uint8_t>(i);
        cap->ptrLen[k] = got;
        ++cap->ptrCount;
    }
    if (g.ctx.inPlugin && g.ctx.inPlugin()) cap->plugin = true;
    if (g.ctx.currentThread) {
        std::uintptr_t t = g.ctx.currentThread();
        if (t) SehReadCaller(t, cap);
    }
}

void CaptureAfter(Capture* cap) {
    std::uint32_t r = cap->retc < kMaxRet ? cap->retc : kMaxRet;
    if (r && cap->retPtr) SehCopy(cap->ret, reinterpret_cast<std::uintptr_t>(cap->retPtr), 8u * r);
    for (std::uint32_t k = 0; k < cap->ptrCount; ++k)
        cap->ptrLenAfter[k] = ReadUpTo(cap->after[k], cap->args[cap->ptrArg[k]], cap->ptrLen[k]);
}

void WriteSummaryLocked(ULONGLONG now) {
    if (!g.out) return;
    char ts[16];
    Stamp(ts, sizeof(ts));
    for (auto& h : g.hooks) {
        std::uint64_t calls = h->dedupe.Calls();
        if (calls == h->lastSummaryCalls) continue;
        std::fprintf(g.out, "# %s calls %s total %llu since_last %llu distinct %zu%s\n", ts, h->name.c_str(),
                     static_cast<unsigned long long>(calls),
                     static_cast<unsigned long long>(calls - h->lastSummaryCalls), h->dedupe.Distinct(),
                     h->dedupe.Full() ? " (line budget used: only counting now)" : "");
        h->lastSummaryCalls = calls;
    }
    std::fflush(g.out);
    g.lastSummary = now;
}

void Log(Hook& h, const Capture& cap) {
    std::uint32_t n = cap.argc < kMaxArgs ? cap.argc : kMaxArgs;
    std::uint32_t r = cap.retc < kMaxRet ? cap.retc : kMaxRet;
    Fingerprint fp;
    fp.Add(cap.program);
    fp.Add(cap.pc);
    fp.Add(cap.plugin);
    fp.Add(cap.argc);
    fp.Add(cap.args, 8u * n);
    fp.Add(cap.ret, 8u * r);
    for (std::uint32_t k = 0; k < cap.ptrCount; ++k) fp.Add(cap.after[k], cap.ptrLenAfter[k]);

    Lock lock;
    ULONGLONG now = GetTickCount64();
    bool log = h.dedupe.ShouldLog(fp.h);
    if (log && g.out) {
        std::string args;
        for (std::uint32_t i = 0; i < n; ++i) {
            std::vector<std::uint8_t> mem, memAfter;
            for (std::uint32_t k = 0; k < cap.ptrCount; ++k) {
                if (cap.ptrArg[k] != i) continue;
                mem.assign(cap.before[k], cap.before[k] + cap.ptrLen[k]);
                memAfter.assign(cap.after[k], cap.after[k] + cap.ptrLenAfter[k]);
            }
            if (i) args += ",";
            args += FormatCell(cap.args[i], mem, memAfter);
        }
        if (cap.argc > kMaxArgs) args += ",...";
        std::string ret;
        for (std::uint32_t i = 0; i < r; ++i) {
            if (i) ret += ",";
            ret += FormatCell(cap.ret[i], {}, {});
        }
        char ts[16], prog[16] = "?", pc[16] = "?";
        Stamp(ts, sizeof(ts));
        if (cap.plugin) std::snprintf(prog, sizeof(prog), "plugin");
        else if (cap.haveProgram) std::snprintf(prog, sizeof(prog), "0x%08X", cap.program);
        if (cap.havePc && !cap.plugin) std::snprintf(pc, sizeof(pc), "0x%X", cap.pc);
        std::fprintf(g.out, "%s\t%lu\t%s\t%s\t%s\t0x%X\t%s\t%s\n", ts, GetCurrentThreadId(), prog, pc,
                     h.name.c_str(), h.rva, args.c_str(), ret.c_str());
        std::fflush(g.out);
        g.lines.fetch_add(1, std::memory_order_relaxed);
    }
    if (g.cfg.summarySeconds && now - g.lastSummary >= 1000ull * g.cfg.summarySeconds) WriteSummaryLocked(now);
}

thread_local int t_depth = 0;

void Dispatch(rage::ViNativeContext* ctx, std::uint32_t index) {
    Hook& h = *g.hooks[index];
    if (t_depth > 0) {  // a traced handler calling another: log only the outer call
        h.original(ctx);
        return;
    }
    ++t_depth;
    Capture cap;
    CaptureBefore(ctx, &cap);
    h.original(ctx);
    CaptureAfter(&cap);
    try {
        Log(h, cap);
    } catch (...) {  // never let the tracer throw into the VM
    }
    --t_depth;
}

// ---------------------------------------------------------------- file writes (NtCreateFile)
struct UnicodeString { USHORT Length, MaximumLength; PWSTR Buffer; };
struct ObjectAttributes {
    ULONG Length;
    HANDLE RootDirectory;
    UnicodeString* ObjectName;
    ULONG Attributes;
    PVOID SecurityDescriptor, SecurityQualityOfService;
};
using NtCreateFileFn = LONG(NTAPI*)(PHANDLE, ACCESS_MASK, ObjectAttributes*, PVOID, PLARGE_INTEGER, ULONG, ULONG, ULONG,
                                    ULONG, PVOID, ULONG);
NtCreateFileFn g_ntCreateFile = nullptr;
thread_local bool t_inFileHook = false;

bool SehCopyName(const ObjectAttributes* oa, wchar_t* out, std::size_t cap, bool* relative) {
    __try {
        out[0] = 0;
        if (!oa || !oa->ObjectName || !oa->ObjectName->Buffer) return false;
        std::size_t n = oa->ObjectName->Length / 2;
        if (n >= cap) n = cap - 1;
        std::memcpy(out, oa->ObjectName->Buffer, n * 2);
        out[n] = 0;
        *relative = oa->RootDirectory != nullptr;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void LogFileOpen(const ObjectAttributes* oa, ACCESS_MASK access, ULONG disposition, LONG status) {
    wchar_t name[600];
    bool relative = false;
    if (!SehCopyName(oa, name, 600, &relative)) return;
    std::wstring w(name);
    std::wstring lower = w;
    for (auto& ch : lower) ch = static_cast<wchar_t>(towlower(ch));
    if (lower.find(L"\\shvi\\") != std::wstring::npos) return;  // our own logs
    char utf8[1800];
    int len = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, utf8, sizeof(utf8), nullptr, nullptr);
    if (len <= 0) return;
    static const char* kDisp[] = {"supersede", "open", "create", "open_if", "overwrite", "overwrite_if"};
    char ts[16];
    Stamp(ts, sizeof(ts));
    Lock lock;
    if (!g.out) return;
    std::fprintf(g.out, "%s\t%lu\tfile\t-\tFILE_WRITE_OPEN\t-\t\"%s\"%s,access=0x%lX,%s\tstatus=0x%lX\n", ts,
                 GetCurrentThreadId(), utf8, relative ? "(relative)" : "", access,
                 disposition < 6 ? kDisp[disposition] : "?", static_cast<unsigned long>(status));
    std::fflush(g.out);
}

LONG NTAPI NtCreateFileDetour(PHANDLE h, ACCESS_MASK access, ObjectAttributes* oa, PVOID iosb, PLARGE_INTEGER alloc,
                              ULONG attrs, ULONG share, ULONG disposition, ULONG options, PVOID ea, ULONG eaLen) {
    LONG st = g_ntCreateFile(h, access, oa, iosb, alloc, attrs, share, disposition, options, ea, eaLen);
    constexpr ACCESS_MASK kWrite = GENERIC_WRITE | GENERIC_ALL | FILE_WRITE_DATA | FILE_APPEND_DATA;
    constexpr ULONG kDirectory = 0x00000001;  // FILE_DIRECTORY_FILE
    bool writes = (access & kWrite) != 0 || disposition == 0 || disposition == 2 || disposition >= 4;
    if (writes && !(options & kDirectory) && !t_inFileHook) {
        t_inFileHook = true;
        try {
            LogFileOpen(oa, access, disposition, st);
        } catch (...) {
        }
        t_inFileHook = false;
    }
    return st;
}

bool InstallFileHook() {
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    void* fn = ntdll ? reinterpret_cast<void*>(GetProcAddress(ntdll, "NtCreateFile")) : nullptr;
    if (!fn) return false;
    void* original = nullptr;
    if (MH_CreateHook(fn, reinterpret_cast<void*>(&NtCreateFileDetour), &original) != MH_OK) return false;
    g_ntCreateFile = reinterpret_cast<NtCreateFileFn>(original);
    return MH_EnableHook(fn) == MH_OK;
}

std::string ReadText(const std::wstring& path, bool* exists) {
    std::FILE* f = _wfopen(path.c_str(), L"rb");
    *exists = f != nullptr;
    if (!f) return {};
    std::string text;
    char buf[4096];
    for (std::size_t n; (n = std::fread(buf, 1, sizeof(buf), f)) > 0;) text.append(buf, n);
    std::fclose(f);
    return text;
}

}  // namespace

std::string Install(const InstallContext& ctx) {
    bool exists = false;
    std::string text = ReadText(ctx.shviDir + L"native_trace.txt", &exists);
    if (!exists) return "native trace off (no shvi\\native_trace.txt)";
    g.ctx = ctx;
    g.cfg = ParseConfig(text);
    std::wstring logPath = ctx.shviDir + L"native_trace.log";
    MoveFileExW(logPath.c_str(), (ctx.shviDir + L"native_trace.prev.log").c_str(), MOVEFILE_REPLACE_EXISTING);
    g.out = _wfopen(logPath.c_str(), L"w");
    if (!g.out) return "native trace off (cannot write shvi\\native_trace.log)";
    char ts[16];
    Stamp(ts, sizeof(ts));
    SYSTEMTIME st;
    GetLocalTime(&st);
    std::fprintf(g.out, "# ScriptHook VI native trace, build %u, started %04u-%02u-%02u %s (local time)\n", ctx.build,
                 st.wYear, st.wMonth, st.wDay, ts);
    std::fprintf(g.out, "# columns: time\tos_thread\tprogram\tpc\tnative\trva\targs\treturns\n");
    std::fprintf(g.out, "# program = name hash of the calling script program (\"plugin\" = a ScriptHook VI plugin), "
                        "pc = code offset of the call in that program\n");
    for (const auto& e : g.cfg.errors) std::fprintf(g.out, "# config error, %s\n", e.c_str());

    MH_STATUS mh = MH_Initialize();
    if (mh != MH_OK && mh != MH_ERROR_ALREADY_INITIALIZED) {
        std::fprintf(g.out, "# MinHook init failed (%d)\n", static_cast<int>(mh));
        std::fflush(g.out);
        return "native trace off (MinHook init failed)";
    }

    bool files = g.cfg.fileWrites && InstallFileHook();
    std::fprintf(g.out, "# file write watch: %s\n", files ? "on" : (g.cfg.fileWrites ? "FAILED" : "off"));

    // Select table entries: by name, prefix, rva or range; one hook per handler address.
    std::size_t selected = 0, idMismatch = 0, outside = 0, failed = 0;
    std::vector<const NativeEntry*> picks;
    if (ctx.table) {
        std::unordered_set<std::uint32_t> rvas;
        for (const auto& e : ctx.table->natives) {
            if (!Selected(g.cfg, e.name, e.rva) || !rvas.insert(e.rva).second) continue;
            ++selected;
            if (e.rva == 0 || e.rva >= ctx.imageSize) { ++outside; continue; }
            std::uint64_t id = 0;
            if (ctx.readHandlerId && (!ctx.readHandlerId(ctx.imageBase + e.rva, &id) || id != e.id)) {
                ++idMismatch;
                std::fprintf(g.out, "# skipped %s at 0x%X: handler id does not match the table\n", e.name.c_str(), e.rva);
                continue;
            }
            picks.push_back(&e);
        }
    } else if (!g.cfg.Empty()) {
        std::fprintf(g.out, "# no native table loaded: install nativedb\\db\\<build>\\native_table_full.json as "
                            "shvi\\natives\\<build>.json to trace natives\n");
    }
    for (const auto& n : g.cfg.names) {
        bool found = false;
        if (ctx.table)
            for (const auto& e : ctx.table->natives) found = found || e.name == n;
        if (!found) std::fprintf(g.out, "# config names %s, which the installed table does not have\n", n.c_str());
    }

    std::uint8_t* stubs = nullptr;
    if (!picks.empty()) {
        stubs = static_cast<std::uint8_t*>(
            VirtualAlloc(nullptr, picks.size() * 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    }
    if (!picks.empty() && !stubs) {
        std::fprintf(g.out, "# could not allocate %zu stubs\n", picks.size());
        picks.clear();
    }
    g.hooks.reserve(picks.size());
    for (const NativeEntry* e : picks) {
        auto h = std::make_unique<Hook>();
        h->name = e->name;
        h->rva = e->rva;
        h->dedupe = Dedupe(g.cfg.maxLines);
        auto index = static_cast<std::uint32_t>(g.hooks.size());
        std::uint8_t* stub = stubs + 32u * index;
        WriteStub(stub, index, reinterpret_cast<std::uint64_t>(&Dispatch));
        void* target = reinterpret_cast<void*>(ctx.imageBase + e->rva);
        void* original = nullptr;
        MH_STATUS s = MH_CreateHook(target, stub, &original);
        if (s != MH_OK) {
            ++failed;
            std::fprintf(g.out, "# could not hook %s at 0x%X (MinHook %d)\n", e->name.c_str(), e->rva, static_cast<int>(s));
            continue;
        }
        h->original = reinterpret_cast<rage::ViNativeHandler>(original);
        g.hooks.push_back(std::move(h));  // index stays valid: a failed hook is never pushed, so reuse its stub
        if (MH_QueueEnableHook(target) != MH_OK) ++failed;
    }
    FlushInstructionCache(GetCurrentProcess(), stubs, picks.size() * 32);
    MH_STATUS applied = g.hooks.empty() ? MH_OK : MH_ApplyQueued();
    for (const auto& h : g.hooks) std::fprintf(g.out, "# tracing %s at 0x%X\n", h->name.c_str(), h->rva);
    std::fprintf(g.out, "# %zu natives traced (%zu selected, %zu id mismatch, %zu outside the image, %zu hook failures)%s\n",
                 g.hooks.size(), selected, idMismatch, outside, failed, applied == MH_OK ? "" : " ENABLE FAILED");
    std::fflush(g.out);
    g.lastSummary = GetTickCount64();

    char line[256];
    std::snprintf(line, sizeof(line), "native trace on: %zu natives, file writes %s (shvi\\native_trace.log)",
                  g.hooks.size(), files ? "on" : "off");
    return line;
}

}  // namespace shvi::gta6::trace
