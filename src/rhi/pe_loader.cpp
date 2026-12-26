#include "rhi/pe_loader.h"

#ifdef RHI_HAVE_PE_LOADER

#include <asm/prctl.h>
#include <csetjmp>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <strings.h>
#include <ctime>
#include <fcntl.h>
#include <math.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <atomic>
#include <cmath>
#include <vector>

namespace rhi::pe
{
    namespace
    {
        // ---- the image ----------------------------------------------------------------------------------------------
        struct Directory
        {
            uint32_t rva, size;
        };
        struct Section
        {
            char name[8];
            uint32_t virtualSize, rva, rawSize, rawOffset;
            uint32_t unused[3];
            uint32_t flags;
        };
        static_assert(sizeof(Section) == 40);

        uint8_t *g_base = nullptr;
        size_t g_size = 0;
        Directory g_exports{};
        const uint8_t *g_tlsTemplate = nullptr;
        size_t g_tlsTemplateSize = 0, g_tlsSize = 0;

        template <class T>
        T read(const uint8_t *at)
        {
            T v;
            std::memcpy(&v, at, sizeof v);
            return v;
        }

        // ---- leaving a call that cannot go on -------------------------------------------------------------------------
        struct Escape
        {
            jmp_buf env;
            const char *why = "";
        };
        thread_local Escape *t_escape = nullptr;

        [[noreturn]] void leave(const char *why)
        {
            if (!t_escape)
            {
                std::fprintf(stderr, "[pe] %s outside a call\n", why);
                std::abort();
            }
            t_escape->why = why;
            _longjmp(t_escape->env, 1);
        }

        // an import that is only reached on paths this DLL does not take in the game (localised number formats, the report
        // of a failed check): it ends the call by name instead of guessing
        template <size_t N>
        struct Name
        {
            char text[N];
            constexpr Name(const char (&s)[N])
            {
                for (size_t i = 0; i < N; ++i)
                    text[i] = s[i];
            }
        };
        template <Name kName>
        RHI_MS_ABI void refuse()
        {
            leave(kName.text);
        }

        // ---- the Windows functions the DLL imports --------------------------------------------------------------------
        // a host function under the Windows calling convention
        template <auto F, class T = decltype(F)>
        struct Host;
        template <auto F, class R, class... A>
        struct Host<F, R (*)(A...)>
        {
            static RHI_MS_ABI R call(A... a) { return F(a...); }
        };
        template <auto F, class R, class... A>
        struct Host<F, R (*)(A...) noexcept>
        {
            static RHI_MS_ABI R call(A... a) { return F(a...); }
        };

        int cmp(const char *a, const char *b) { return std::strcmp(a, b); }

        RHI_MS_ABI uint64_t zero() { return 0; }
        RHI_MS_ABI void nothing() {}

        using Callback = RHI_MS_ABI void (*)();
        using CallbackE = RHI_MS_ABI int (*)();
        RHI_MS_ABI void initTerm(Callback *at, Callback *end)
        {
            for (; at < end; ++at)
                if (*at)
                    (*at)();
        }
        RHI_MS_ABI int initTermE(CallbackE *at, CallbackE *end)
        {
            for (; at < end; ++at)
                if (*at)
                    if (const int r = (*at)())
                        return r;
            return 0;
        }

        struct ExceptionData
        {
            const char *what;
            bool owned;
        };
        RHI_MS_ABI void exceptionCopy(const ExceptionData *from, ExceptionData *to) { *to = {from->what, false}; }

        // std::mutex: 80 bytes, zero or set by _Mtx_init_in_situ. Its inline code reads the count at +0x4C, which stays 0;
        // the lock is in the space of the critical section.
        struct Mutex
        {
            int32_t type, pad;
            uint64_t owner;
            uint64_t depth;
            uint8_t rest[56];
        };
        static_assert(sizeof(Mutex) == 80);
        uint64_t self()
        {
            static thread_local char id;
            return reinterpret_cast<uint64_t>(&id);
        }
        RHI_MS_ABI void mutexInit(Mutex *m, int type)
        {
            std::memset(m, 0, sizeof *m);
            m->type = type;
        }
        RHI_MS_ABI int mutexLock(Mutex *m)
        {
            std::atomic_ref<uint64_t> owner(m->owner);
            if (owner.load(std::memory_order_relaxed) != self())
                for (uint64_t none = 0; !owner.compare_exchange_weak(none, self(), std::memory_order_acquire); none = 0)
                    sched_yield();
            ++m->depth;
            return 0;
        }
        RHI_MS_ABI int mutexUnlock(Mutex *m)
        {
            if (--m->depth == 0)
                std::atomic_ref<uint64_t>(m->owner).store(0, std::memory_order_release);
            return 0;
        }

        // SRW locks and the condition variable: only behind the compiler's guard for static variables
        RHI_MS_ABI void srwLock(uint64_t *lock)
        {
            std::atomic_ref<uint64_t> l(*lock);
            for (uint64_t free = 0; !l.compare_exchange_weak(free, 1, std::memory_order_acquire); free = 0)
                sched_yield();
        }
        RHI_MS_ABI void srwUnlock(uint64_t *lock) { std::atomic_ref<uint64_t>(*lock).store(0, std::memory_order_release); }
        RHI_MS_ABI int conditionSleep(void *, uint64_t *lock, uint32_t, uint32_t)
        {
            srwUnlock(lock); // the caller looks at its condition again: a wake-up without a reason is allowed
            sched_yield();
            srwLock(lock);
            return 1;
        }

        uint64_t clockNs(clockid_t id)
        {
            timespec t{};
            clock_gettime(id, &t);
            return static_cast<uint64_t>(t.tv_sec) * 1000000000ull + static_cast<uint64_t>(t.tv_nsec);
        }
        RHI_MS_ABI uint64_t tickCount() { return clockNs(CLOCK_MONOTONIC) / 1000000ull; }
        RHI_MS_ABI int performanceCounter(uint64_t *out)
        {
            *out = clockNs(CLOCK_MONOTONIC);
            return 1;
        }
        RHI_MS_ABI void systemTime(uint64_t *out) { *out = clockNs(CLOCK_REALTIME) / 100ull + 116444736000000000ull; } // since 1601
        RHI_MS_ABI uint32_t threadId() { return static_cast<uint32_t>(syscall(SYS_gettid)); }
        RHI_MS_ABI uint32_t processId() { return static_cast<uint32_t>(getpid()); }
        RHI_MS_ABI uint64_t currentProcess() { return ~uint64_t{0}; }
        RHI_MS_ABI int processorFeature(uint32_t feature) { return feature != 23u; } // 23: __fastfail (int 29h), not here
        RHI_MS_ABI void listInit(uint64_t *head) { head[0] = head[1] = 0; }

        RHI_MS_ABI int toWide(uint32_t, uint32_t, const char *from, int length, char16_t *to, int room)
        {
            const int n = length < 0 ? static_cast<int>(std::strlen(from)) + 1 : length;
            if (!room)
                return n;
            if (n > room)
                return 0;
            for (int i = 0; i < n; ++i)
                to[i] = static_cast<unsigned char>(from[i]); // the DLL's own texts: ASCII
            return n;
        }
        size_t length16(const char16_t *s)
        {
            size_t n = 0;
            while (s[n])
                ++n;
            return n;
        }
        RHI_MS_ABI int toNarrow(uint32_t, uint32_t, const char16_t *from, int length, char *to, int room, const char *, int *)
        {
            const int n = length < 0 ? static_cast<int>(length16(from)) + 1 : length;
            if (!room)
                return n;
            if (n > room)
                return 0;
            for (int i = 0; i < n; ++i)
                to[i] = from[i] < 0x80 ? static_cast<char>(from[i]) : '?';
            return n;
        }
        RHI_MS_ABI uint64_t multibyte(char16_t *to, const char *from, uint64_t n, void *, const void *)
        {
            if (!from || !n)
                return 0;
            if (to)
                *to = static_cast<unsigned char>(*from);
            return *from ? 1 : 0;
        }

        RHI_MS_ABI int copyWide(char16_t *to, uint64_t room, const char16_t *from)
        {
            const size_t n = length16(from) + 1;
            if (!to || !room)
                return 22;
            if (n > room)
            {
                to[0] = 0;
                return 34;
            }
            std::memcpy(to, from, n * sizeof(char16_t));
            return 0;
        }
        RHI_MS_ABI int copyNarrow(char *to, uint64_t room, const char *from, uint64_t count)
        {
            if (!to || !room)
                return 22;
            const size_t n = strnlen(from, count);
            const bool truncate = count == ~uint64_t{0};
            if (n >= room && !truncate)
            {
                to[0] = 0;
                return 34;
            }
            const size_t copied = n < room ? n : room - 1;
            std::memcpy(to, from, copied);
            to[copied] = 0;
            return copied == n ? 0 : 80;
        }
        RHI_MS_ABI int noVariable(uint64_t *size, char *buffer, uint64_t room, const char *)
        {
            if (size)
                *size = 0;
            if (buffer && room)
                buffer[0] = 0;
            return 0;
        }

        // printf with Windows' argument list (8 bytes each) and lengths; %s is of the format's own width
        template <class C>
        std::basic_string<C> print(const C *format, const uint8_t *args)
        {
            std::basic_string<C> out;
            auto next = [&] {
                const uint64_t v = read<uint64_t>(args);
                args += 8;
                return v;
            };
            auto add = [&](const char *text) {
                for (; *text; ++text)
                    out += static_cast<C>(static_cast<unsigned char>(*text));
            };
            for (const C *f = format; *f; ++f)
            {
                if (*f != '%')
                {
                    out += *f;
                    continue;
                }
                std::string spec = "%";
                bool wide = false, narrow = false, eight = false;
                for (++f; *f && !((*f >= 'a' && *f <= 'z') || (*f >= 'A' && *f <= 'Z') || *f == '%'); ++f)
                {
                    if (*f == '*')
                        spec += std::to_string(static_cast<int32_t>(next()));
                    else
                        spec += static_cast<char>(*f);
                }
                for (;; ++f)
                {
                    if (*f == 'l')
                        eight |= f[1] == 'l', wide = true;
                    else if (*f == 'z' || *f == 'j' || *f == 't')
                        eight = true;
                    else if (*f == 'I' && f[1] == '6' && f[2] == '4')
                        eight = true, f += 2;
                    else if (*f == 'h')
                        narrow = true;
                    else if (*f == 'w')
                        wide = true;
                    else
                        break;
                }
                if (!*f)
                    break;
                char text[512];
                const char kind = static_cast<char>(*f);
                switch (kind)
                {
                case '%': out += static_cast<C>('%'); break;
                case 'c': out += static_cast<C>(next()); break;
                case 's':
                case 'S':
                {
                    const uint64_t p = next();
                    bool sixteen = sizeof(C) == 2;
                    if (kind == 'S')
                        sixteen = !sixteen;
                    if (wide)
                        sixteen = true;
                    if (narrow)
                        sixteen = false;
                    if (!p)
                        add("(null)");
                    else if (sixteen)
                        for (auto *s = reinterpret_cast<const char16_t *>(p); *s; ++s)
                            out += static_cast<C>(*s);
                    else
                        add(reinterpret_cast<const char *>(p));
                    break;
                }
                case 'd':
                case 'i':
                {
                    const uint64_t v = next();
                    std::snprintf(text, sizeof text, (spec + "lld").c_str(),
                                  eight ? static_cast<long long>(v) : static_cast<long long>(static_cast<int32_t>(v)));
                    add(text);
                    break;
                }
                case 'u':
                case 'x':
                case 'X':
                case 'o':
                {
                    const uint64_t v = next();
                    std::snprintf(text, sizeof text, (spec + "ll" + kind).c_str(),
                                  static_cast<unsigned long long>(eight ? v : static_cast<uint32_t>(v)));
                    add(text);
                    break;
                }
                case 'p':
                    std::snprintf(text, sizeof text, "%016llX", static_cast<unsigned long long>(next()));
                    add(text);
                    break;
                case 'f':
                case 'F':
                case 'e':
                case 'E':
                case 'g':
                case 'G':
                {
                    const uint64_t v = next();
                    double d;
                    std::memcpy(&d, &v, sizeof d);
                    std::snprintf(text, sizeof text, (spec + kind).c_str(), d);
                    add(text);
                    break;
                }
                default: // not one of the DLL's: shown as written
                    next();
                    add((spec + kind).c_str());
                    break;
                }
            }
            return out;
        }
        template <class C>
        int finish(C *to, uint64_t room, const C *format, const uint8_t *args, bool strict)
        {
            const std::basic_string<C> text = print(format, args);
            if (!to || !room)
                return strict ? -1 : static_cast<int>(text.size());
            const size_t n = text.size() < room ? text.size() : room - 1;
            std::memcpy(to, text.data(), n * sizeof(C));
            to[n] = 0;
            return n == text.size() || !strict ? static_cast<int>(text.size()) : -1;
        }
        RHI_MS_ABI int printWide(uint64_t, char16_t *to, uint64_t room, const char16_t *format, void *, const uint8_t *args)
        {
            return finish(to, room, format, args, true);
        }
        RHI_MS_ABI int printNarrow(uint64_t, char *to, uint64_t room, const char *format, void *, const uint8_t *args)
        {
            return finish(to, room, format, args, false);
        }

        bool verbose()
        {
            static const bool on = std::getenv("PS2X_FSR_DEBUG") != nullptr;
            return on;
        }
        RHI_MS_ABI void debugNarrow(const char *text)
        {
            if (verbose())
                std::fprintf(stderr, "[fsr] %s\n", text);
        }
        RHI_MS_ABI void debugWide(const char16_t *text)
        {
            if (!verbose())
                return;
            std::string s;
            for (; *text; ++text)
                s += *text < 0x80 ? static_cast<char>(*text) : '?';
            std::fprintf(stderr, "[fsr] %s\n", s.c_str());
        }

        // Of the DLLs it may load while it runs (AMD's own driver interface among them) only gdi32.dll is there: its
        // functions come from the resolver.
        Resolver g_resolver = nullptr;
        RHI_MS_ABI void *loadLibrary(const char *name) { return name && strcasecmp(name, "gdi32.dll") == 0 ? &g_resolver : nullptr; }
        RHI_MS_ABI void *procAddress(void *library, const char *name)
        {
            const bool byName = reinterpret_cast<uintptr_t>(name) > 0xFFFFu; // else an ordinal
            return library == &g_resolver && byName && g_resolver ? g_resolver(name) : nullptr;
        }

        // FP_*: Windows' values
        int kind(double v)
        {
            switch (std::fpclassify(v))
            {
            case FP_INFINITE: return 1;
            case FP_NAN: return 2;
            case FP_ZERO: return 0;
            case FP_SUBNORMAL: return -2;
            default: return -1;
            }
        }
        RHI_MS_ABI int16_t classD(double v) { return static_cast<int16_t>(kind(v)); }
        RHI_MS_ABI int16_t classF(float v)
        {
            return static_cast<int16_t>(std::fpclassify(v) == FP_SUBNORMAL ? -2 : kind(v));
        }
        RHI_MS_ABI int signD(double v) { return std::signbit(v) ? 0x8000 : 0; }
        RHI_MS_ABI int signF(float v) { return std::signbit(v) ? 0x8000 : 0; }

        // data imports: std::locale::id objects and their counter
        alignas(16) uint64_t g_ids[3] = {};

        struct Known
        {
            const char *name;
            const void *at;
        };
#define FN(name, function) {name, reinterpret_cast<const void *>(function)}
#define REFUSE(name) {name, reinterpret_cast<const void *>(&refuse<name>)}
        const Known kKnown[] = {
            // the C runtime
            FN("memcpy", (&Host<&::memcpy>::call)), FN("memmove", (&Host<&::memmove>::call)), FN("memset", (&Host<&::memset>::call)),
            FN("memcmp", (&Host<&::memcmp>::call)), FN("malloc", (&Host<&::malloc>::call)), FN("free", (&Host<&::free>::call)),
            FN("calloc", (&Host<&::calloc>::call)), FN("strcmp", (&Host<&cmp>::call)), FN("log2", (&Host<static_cast<double (*)(double)>(&::log2)>::call)),
            FN("floor", (&Host<static_cast<double (*)(double)>(&::floor)>::call)), FN("floorf", (&Host<&::floorf>::call)),
            FN("cosf", (&Host<&::cosf>::call)), FN("sinf", (&Host<&::sinf>::call)), FN("tanf", (&Host<&::tanf>::call)),
            FN("atanf", (&Host<&::atanf>::call)), FN("powf", (&Host<&::powf>::call)), FN("roundf", (&Host<&::roundf>::call)),
            FN("log2f", (&Host<&::log2f>::call)), FN("exp2f", (&Host<&::exp2f>::call)), FN("_dclass", &classD), FN("_ldclass", &classD),
            FN("_fdclass", &classF), FN("_dsign", &signD), FN("_ldsign", &signD), FN("_fdsign", &signF),
            FN("wcscpy_s", &copyWide), FN("strncpy_s", &copyNarrow), FN("getenv_s", &noVariable),
            FN("__stdio_common_vswprintf_s", &printWide), FN("__stdio_common_vsprintf", &printNarrow), FN("_callnewh", &zero),
            FN("_initterm", &initTerm), FN("_initterm_e", &initTermE), FN("_seh_filter_dll", &zero), FN("_configure_narrow_argv", &zero),
            FN("_initialize_narrow_environment", &zero), FN("_initialize_onexit_table", &zero), FN("_register_onexit_function", &zero),
            FN("_execute_onexit_table", &zero), FN("_crt_atexit", &zero), FN("_cexit", &nothing), // the image stays loaded
            FN("__std_type_info_destroy_list", &nothing), FN("__std_exception_copy", &exceptionCopy), FN("__std_exception_destroy", &nothing),
            REFUSE("_CxxThrowException"), REFUSE("__CxxFrameHandler4"), REFUSE("__C_specific_handler"), REFUSE("__std_terminate"),
            REFUSE("_purecall"), REFUSE("_invoke_watson"),
            // the C++ library
            FN("_Mtx_init_in_situ", &mutexInit), FN("_Mtx_lock", &mutexLock), FN("_Mtx_unlock", &mutexUnlock), FN("_Mbrtowc", &multibyte),
            {"?_Id_cnt@id@locale@std@@0HA", &g_ids[0]}, {"?id@?$numpunct@D@std@@2V0locale@2@A", &g_ids[1]},
            {"?id@?$numpunct@_W@std@@2V0locale@2@A", &g_ids[2]},
            REFUSE("?_Throw_Cpp_error@std@@YAXH@Z"), REFUSE("?_Xlength_error@std@@YAXPEBD@Z"), REFUSE("?_Xbad_alloc@std@@YAXXZ"),
            REFUSE("?_Decref@facet@locale@std@@UEAAPEAV_Facet_base@3@XZ"), REFUSE("?_Incref@facet@locale@std@@UEAAXXZ"),
            REFUSE("?_Gettrue@_Locinfo@std@@QEBAPEBDXZ"), REFUSE("?_Getfalse@_Locinfo@std@@QEBAPEBDXZ"),
            REFUSE("?_Getlconv@_Locinfo@std@@QEBAPEBUlconv@@XZ"), REFUSE("??1_Locinfo@std@@QEAA@XZ"),
            REFUSE("??0_Locinfo@std@@QEAA@PEBD@Z"), REFUSE("??1facet@locale@std@@MEAA@XZ"), REFUSE("??0facet@locale@std@@IEAA@_K@Z"),
            REFUSE("?_Getcvt@_Locinfo@std@@QEBA?AU_Cvtvec@@XZ"), REFUSE("??1_Lockit@std@@QEAA@XZ"), REFUSE("??0_Lockit@std@@QEAA@H@Z"),
            REFUSE("?_Getgloballocale@locale@std@@CAPEAV_Locimp@12@XZ"), REFUSE("?_Init@locale@std@@CAPEAV_Locimp@12@_N@Z"),
            // Windows
            FN("AcquireSRWLockExclusive", &srwLock), FN("ReleaseSRWLockExclusive", &srwUnlock), FN("SleepConditionVariableSRW", &conditionSleep),
            FN("WakeAllConditionVariable", &nothing), FN("IsProcessorFeaturePresent", &processorFeature), FN("GetCurrentProcess", &currentProcess),
            FN("GetCurrentProcessId", &processId), FN("GetCurrentThreadId", &threadId), FN("GetTickCount64", &tickCount),
            FN("QueryPerformanceCounter", &performanceCounter), FN("GetSystemTimeAsFileTime", &systemTime), FN("MultiByteToWideChar", &toWide),
            FN("WideCharToMultiByte", &toNarrow), FN("DisableThreadLibraryCalls", &zero), FN("InitializeSListHead", &listInit),
            FN("OutputDebugStringA", &debugNarrow), FN("OutputDebugStringW", &debugWide), FN("IsDebuggerPresent", &zero), FN("DebugBreak", &nothing),
            FN("GetModuleHandleA", &zero), FN("GetModuleFileNameA", &zero), FN("LoadLibraryA", &loadLibrary), FN("LoadLibraryExA", &zero),
            FN("GetProcAddress", &procAddress), FN("FreeLibrary", &zero), FN("GetFileVersionInfoA", &zero), FN("GetFileVersionInfoSizeA", &zero),
            FN("VerQueryValueA", &zero),
            // the report of a failed check
            REFUSE("TerminateProcess"), REFUSE("SetUnhandledExceptionFilter"), REFUSE("UnhandledExceptionFilter"), REFUSE("RtlVirtualUnwind"),
            REFUSE("RtlLookupFunctionEntry"), REFUSE("RtlCaptureContext"),
        };
#undef FN
#undef REFUSE

        // ---- the thread block -------------------------------------------------------------------------------------------
        struct Thread
        {
            alignas(16) uint8_t block[0x80] = {}; // +0x08 stack base, +0x10 stack limit, +0x30 itself, +0x58 the TLS slots
            void *slots[1] = {};
            std::vector<uint8_t> tls;

            void *get()
            {
                if (tls.empty())
                {
                    tls.assign(g_tlsSize + 16, 0);
                    if (g_tlsTemplateSize)
                        std::memcpy(tls.data(), g_tlsTemplate, g_tlsTemplateSize);
                    slots[0] = tls.data();
                    auto put = [&](size_t at, const void *v) { std::memcpy(block + at, &v, 8); };
                    put(0x08, this); // told apart from other threads' only; a limit of 0 leaves large frames unprobed
                    put(0x30, block);
                    put(0x58, slots);
                }
                return block;
            }
        };

        bool fail(std::string &error, std::string text)
        {
            error = std::move(text);
            return false;
        }

        bool map(const std::vector<uint8_t> &file, Resolver resolver, std::string &error, uint32_t &entry)
        {
            const size_t size = file.size();
            if (size < 0x40 || file[0] != 'M' || file[1] != 'Z')
                return fail(error, "not a DLL");
            const size_t pe = read<uint32_t>(&file[0x3C]);
            if (pe > size || size - pe < 24 + 240 || std::memcmp(&file[pe], "PE\0\0", 4) != 0 || read<uint16_t>(&file[pe + 4]) != 0x8664 ||
                read<uint16_t>(&file[pe + 24]) != 0x20B)
                return fail(error, "not an x86-64 DLL");
            const uint8_t *optional = &file[pe + 24];
            const size_t count = read<uint16_t>(&file[pe + 6]), optionalSize = read<uint16_t>(&file[pe + 20]);
            entry = read<uint32_t>(optional + 16);
            const uint64_t wanted = read<uint64_t>(optional + 24);
            const size_t imageSize = read<uint32_t>(optional + 56), headers = read<uint32_t>(optional + 60);
            auto directory = [&](size_t i) { return read<Directory>(optional + 112 + 8 * i); };
            const size_t table = pe + 24 + optionalSize;
            if (read<uint32_t>(optional + 108) < 16 || table > size || (size - table) / sizeof(Section) < count || headers > size ||
                headers > imageSize || entry >= imageSize || imageSize > (512u << 20))
                return fail(error, "a damaged DLL");
            void *memory = mmap(nullptr, imageSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (memory == MAP_FAILED)
                return fail(error, "no memory for it");
            uint8_t *base = static_cast<uint8_t *>(memory);
            auto drop = [&](std::string text) {
                munmap(memory, imageSize);
                return fail(error, std::move(text));
            };
            auto inside = [&](size_t rva, size_t n) { return rva <= imageSize && n <= imageSize - rva; };
            std::memcpy(base, file.data(), headers);
            std::vector<Section> sections(count);
            for (size_t i = 0; i < count; ++i)
            {
                const Section s = sections[i] = read<Section>(&file[table + i * sizeof(Section)]);
                const size_t n = s.rawSize < s.virtualSize ? s.rawSize : s.virtualSize;
                if (!inside(s.rva, s.virtualSize) || s.rawOffset > size || n > size - s.rawOffset || (s.rva & 0xFFFu))
                    return drop("a damaged DLL (sections)");
                std::memcpy(base + s.rva, &file[s.rawOffset], n);
            }

            // relocations: 64-bit addresses only, as x86-64 images have
            const uint64_t delta = reinterpret_cast<uint64_t>(base) - wanted;
            const Directory relocations = directory(5);
            if (!inside(relocations.rva, relocations.size))
                return drop("a damaged DLL (relocations)");
            for (size_t at = 0; at + 8 <= relocations.size;)
            {
                const uint8_t *block = base + relocations.rva + at;
                const uint32_t page = read<uint32_t>(block), n = read<uint32_t>(block + 4);
                if (n < 8 || n > relocations.size - at)
                    return drop("a damaged DLL (relocations)");
                for (uint32_t i = 8; i + 2 <= n; i += 2)
                {
                    const uint16_t e = read<uint16_t>(block + i);
                    if ((e >> 12) == 0)
                        continue;
                    const size_t rva = size_t{page} + (e & 0xFFFu);
                    if ((e >> 12) != 10 || !inside(rva, 8))
                        return drop("a relocation it does not know");
                    const uint64_t v = read<uint64_t>(base + rva) + delta;
                    std::memcpy(base + rva, &v, 8);
                }
                at += n;
            }

            auto text = [&](size_t rva) -> const char * { // a string that ends inside the image
                return rva < imageSize && std::memchr(base + rva, 0, imageSize - rva) ? reinterpret_cast<const char *>(base + rva) : nullptr;
            };
            std::string missing;
            for (size_t at = directory(1).rva; at && inside(at, 20) && read<uint32_t>(base + at + 12); at += 20)
            {
                const char *dll = text(read<uint32_t>(base + at + 12));
                size_t names = read<uint32_t>(base + at), slots = read<uint32_t>(base + at + 16);
                for (names = names ? names : slots;; names += 8, slots += 8)
                {
                    if (!dll || !inside(names, 8) || !inside(slots, 8))
                        return drop("a damaged DLL (imports)");
                    const uint64_t e = read<uint64_t>(base + names);
                    if (!e)
                        break;
                    const char *name = (e >> 63) ? nullptr : text(static_cast<size_t>(e) + 2);
                    const void *found = nullptr;
                    if (name)
                        for (const Known &k : kKnown)
                            if (std::strcmp(k.name, name) == 0)
                                found = k.at;
                    if (name && !found && resolver)
                        found = resolver(name);
                    if (!found)
                        missing += std::string(missing.empty() ? "" : ", ") + dll + "!" + (name ? name : "(by number)");
                    std::memcpy(base + slots, &found, 8);
                }
            }
            if (!missing.empty())
                return drop("it imports what is not provided here: " + missing);

            g_tlsTemplateSize = g_tlsSize = 0;
            if (const Directory tls = directory(9); tls.rva)
            {
                if (!inside(tls.rva, 40))
                    return drop("a damaged DLL (thread data)");
                const uint64_t origin = reinterpret_cast<uint64_t>(base);
                const uint64_t start = read<uint64_t>(base + tls.rva) - origin, end = read<uint64_t>(base + tls.rva + 8) - origin;
                const uint64_t index = read<uint64_t>(base + tls.rva + 16) - origin;
                const size_t blank = read<uint32_t>(base + tls.rva + 32);
                if (start > end || !inside(start, end - start) || !inside(index, 4) || blank > (1u << 20))
                    return drop("a damaged DLL (thread data)");
                g_tlsTemplate = base + start;
                g_tlsTemplateSize = end - start;
                g_tlsSize = g_tlsTemplateSize + blank;
                std::memset(base + index, 0, 4); // slot 0: the only image
            }

            for (const Section &s : sections) // code is never writable
            {
                const int protection = (s.flags & 0x20000000u) ? PROT_READ | PROT_EXEC : (s.flags & 0x80000000u) ? PROT_READ | PROT_WRITE : PROT_READ;
                if (mprotect(base + s.rva, (size_t{s.virtualSize} + 0xFFFu) & ~size_t{0xFFFu}, protection) != 0)
                    return drop("its memory could not be protected");
            }
            g_base = base;
            g_size = imageSize;
            g_exports = directory(0);
            return true;
        }
    }

    bool guarded(void (*body)(void *), void *context, std::string &why)
    {
        static thread_local Thread thread;
        unsigned long before = 0;
        syscall(SYS_arch_prctl, ARCH_GET_GS, &before);
        void *block = thread.get();
        Escape escape;
        Escape *const outer = t_escape;
        t_escape = &escape;
        syscall(SYS_arch_prctl, ARCH_SET_GS, block);
        const bool ok = _setjmp(escape.env) == 0;
        if (ok)
            body(context);
        syscall(SYS_arch_prctl, ARCH_SET_GS, before);
        t_escape = outer;
        if (!ok)
            why = escape.why;
        return ok;
    }

    bool load(const char *path, Resolver resolver, std::string &error)
    {
        if (g_base)
            return fail(error, "another image is loaded");
        const int fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0)
            return fail(error, "no such file");
        struct stat st{};
        std::vector<uint8_t> file;
        if (fstat(fd, &st) == 0 && st.st_size > 0 && st.st_size < (512l << 20))
            file.resize(static_cast<size_t>(st.st_size));
        size_t have = 0;
        while (have < file.size())
        {
            const ssize_t n = ::read(fd, file.data() + have, file.size() - have);
            if (n <= 0)
                break;
            have += static_cast<size_t>(n);
        }
        close(fd);
        if (file.empty() || have != file.size())
            return fail(error, "it could not be read");
        g_resolver = resolver;
        uint32_t entry = 0;
        if (!map(file, resolver, error, entry))
            return false;
        int started = 1;
        std::string why;
        if (entry && !guarded(
                         [&] {
                             using Entry = RHI_MS_ABI int (*)(void *, uint32_t, void *);
                             started = reinterpret_cast<Entry>(g_base + entry)(g_base, 1u, nullptr); // DLL_PROCESS_ATTACH
                         },
                         why))
            return fail(error, "its start failed: " + why);
        return started ? true : fail(error, "its start failed");
    }

    void *symbol(const char *name)
    {
        auto inside = [](size_t rva, size_t n) { return rva <= g_size && n <= g_size - rva; };
        if (!g_base || !inside(g_exports.rva, 40))
            return nullptr;
        const uint8_t *table = g_base + g_exports.rva;
        const size_t functions = read<uint32_t>(table + 20), count = read<uint32_t>(table + 24);
        const size_t addresses = read<uint32_t>(table + 28), names = read<uint32_t>(table + 32), ordinals = read<uint32_t>(table + 36);
        if (functions > 65536 || count > 65536 || !inside(addresses, functions * 4) || !inside(names, count * 4) || !inside(ordinals, count * 2))
            return nullptr;
        for (size_t i = 0; i < count; ++i)
        {
            const size_t at = read<uint32_t>(g_base + names + i * 4), length = std::strlen(name) + 1;
            if (!inside(at, length) || std::memcmp(g_base + at, name, length) != 0)
                continue;
            const size_t ordinal = read<uint16_t>(g_base + ordinals + i * 2);
            const size_t rva = ordinal < functions ? read<uint32_t>(g_base + addresses + ordinal * 4) : g_size;
            return rva < g_size ? g_base + rva : nullptr;
        }
        return nullptr;
    }
}
#endif
