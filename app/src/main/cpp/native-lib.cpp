#include <cstdio>
#include <vector>
#include <string>
#include <jni.h>
#include <android/log.h>
#include <shadowhook.h>
#include <sys/prctl.h>
#include <unwind.h>
#include <dlfcn.h>
#include <cxxabi.h>
#include <unistd.h>
#include "art_thread.h"

#define LOGI(tag, fmt, ...) __android_log_print(ANDROID_LOG_INFO, tag, fmt, ##__VA_ARGS__)

using ExclusiveLockFn = void (*)(void *mutex, void *thread);
ExclusiveLockFn originalLock = nullptr;
void *lockStub = nullptr;
using ExclusiveLockWithTimeoutFn = bool (*)(void *mutex, void *thread, int64_t ms, int32_t ns);
ExclusiveLockWithTimeoutFn originalExclusiveLockWithTimeout = nullptr;
void *exclusiveLockWithTimeoutStub = nullptr;
using HandleSharedLockContentionFn = void (*)(void *rw_mutex, void *thread, int32_t cur_state);
HandleSharedLockContentionFn originalHandleSharedLockContention = nullptr;
void *handleSharedLockContentionStub = nullptr;

namespace {
    thread_local bool g_lock_hook_reentrant = false;

    struct NativeBacktraceState {
        std::vector<void *> frames;
    };

    std::string read_thread_name_by_tid(uint32_t tid) {
        char path[64] = {};
        snprintf(path, sizeof(path), "/proc/self/task/%u/comm", tid);
        FILE *fp = fopen(path, "re");
        if (fp == nullptr) {
            return "<unknown>";
        }
        char name[128] = {};
        if (fgets(name, sizeof(name), fp) == nullptr) {
            fclose(fp);
            return "<unknown>";
        }
        fclose(fp);
        for (size_t i = 0; i < sizeof(name) && name[i] != '\0'; ++i) {
            if (name[i] == '\n') {
                name[i] = '\0';
                break;
            }
        }
        return name;
    }

    std::string read_current_pthread_name() {
        char name[64] = {};
        int ret = prctl(PR_GET_NAME, reinterpret_cast<unsigned long>(name), 0, 0, 0);
        if (ret != 0 || name[0] == '\0') {
            return "<unknown>";
        }
        return name;
    }

    _Unwind_Reason_Code unwind_callback(struct _Unwind_Context *context, void *arg) {
        auto *state = reinterpret_cast<NativeBacktraceState *>(arg);
        if (state == nullptr) {
            return _URC_END_OF_STACK;
        }
        uintptr_t pc = _Unwind_GetIP(context);
        if (pc != 0) {
            state->frames.push_back(reinterpret_cast<void *>(pc));
        }
        return _URC_NO_REASON;
    }

    void append_native_backtrace(std::string *out) {
        if (out == nullptr) {
            return;
        }
        NativeBacktraceState state;
        state.frames.reserve(128);
        _Unwind_Backtrace(unwind_callback, &state);
        size_t skip = 2;
        size_t limit = state.frames.size();
        for (size_t i = skip; i < limit; ++i) {
            void *pc = state.frames[i];
            Dl_info info{};
            const char *lib_name = "<unknown>";
            const char *sym_name = "<unknown>";
            if (dladdr(pc, &info) != 0) {
                if (info.dli_fname != nullptr) {
                    lib_name = info.dli_fname;
                }
                if (info.dli_sname != nullptr) {
                    sym_name = info.dli_sname;
                }
            }
            int status = 0;
            char *demangled = abi::__cxa_demangle(sym_name, nullptr, nullptr, &status);
            const char *pretty = (status == 0 && demangled != nullptr) ? demangled : sym_name;
            uintptr_t offset = 0;
            if (info.dli_saddr != nullptr) {
                offset = reinterpret_cast<uintptr_t>(pc) -
                         reinterpret_cast<uintptr_t>(info.dli_saddr);
            }
            char line[512] = {};
            snprintf(line,
                     sizeof(line),
                     "  N#%zu pc=%p %s (%s+0x%zx)\n",
                     i - skip,
                     pc,
                     lib_name,
                     pretty,
                     static_cast<size_t>(offset));
            out->append(line);
            if (demangled != nullptr) {
                free(demangled);
            }
        }
    }

    void append_art_thread_native_stack(art::Thread *target, std::string *out) {
        if (out == nullptr) {
            return;
        }
        art::Thread *current = art::Thread::Current();
        if (target == nullptr || current == nullptr) {
            out->append("  [art_thread stack unavailable: null thread]\n");
            return;
        }
        if (target != current) {
            out->append("  [art_thread stack unavailable: target is not current thread]\n");
            return;
        }
        out->append("  [art_thread native stack]\n");
        append_native_backtrace(out);
    }

    void log_lock_event(const char *event_name, art::Thread *self) {
        art::Thread *arg_self = self;
        if (self == nullptr) {
            self = art::Thread::Current();
        }
        pid_t native_tid = gettid();
        std::string native_name = read_current_pthread_name();
        std::string stack_dump;
        stack_dump.reserve(4096);
        char header[320] = {};
        if (self != nullptr) {
            uint32_t thin_id = self->GetThreadId();
            uint32_t tid = self->GetTid();
            std::string art_name = read_thread_name_by_tid(tid);
            snprintf(header,
                     sizeof(header),
                     "%s thread=%p thin_id=%u art_name=%s native_tid=%d native_name=%s\n",
                     event_name, self, thin_id, art_name.c_str(), static_cast<int>(native_tid),
                     native_name.c_str());
        } else {
            snprintf(header,
                     sizeof(header),
                     "%s arg_thread=%p thread=<null> native_tid=%d native_name=%s current_thread=%p\n",
                     event_name, arg_self, static_cast<int>(native_tid), native_name.c_str(),
                     art::Thread::Current());
        }
        stack_dump.append(header);
        if (self == nullptr) {
            append_native_backtrace(&stack_dump);
        } else {
            append_art_thread_native_stack(self, &stack_dump);
        }
        LOGI("LOCKHOOK", "%s", stack_dump.c_str());
    }
}  // namespace

void lock_function(void *mutex, void *thread) {
    if (originalLock != nullptr) {
        originalLock(mutex, thread);
    }
    if (g_lock_hook_reentrant) {
        return;
    }
    g_lock_hook_reentrant = true;
    log_lock_event("Mutex::ExclusiveLock", reinterpret_cast<art::Thread *>(thread));
    g_lock_hook_reentrant = false;
}

bool lock_with_timeout_function(void *mutex, void *thread, int64_t ms, int32_t ns) {
    bool result = false;
    if (originalExclusiveLockWithTimeout != nullptr) {
        result = originalExclusiveLockWithTimeout(mutex, thread, ms, ns);
    }
    if (g_lock_hook_reentrant) {
        return result;
    }
    g_lock_hook_reentrant = true;
    log_lock_event("ExclusiveLockWithTimeout", reinterpret_cast<art::Thread *>(thread));
    g_lock_hook_reentrant = false;
    return result;
}

void shared_lock_contention_function(void *rw_mutex, void *thread, int32_t cur_state) {
    if (originalHandleSharedLockContention != nullptr) {
        originalHandleSharedLockContention(rw_mutex, thread, cur_state);
    }
    if (g_lock_hook_reentrant) {
        return;
    }
    g_lock_hook_reentrant = true;
    log_lock_event("ReaderWriterMutex::HandleSharedLockContention",
                   reinterpret_cast<art::Thread *>(thread));
    g_lock_hook_reentrant = false;
}

void hook_one_lock(const char *symbol,
                   void *new_func,
                   void **orig_func,
                   void **stub_slot,
                   const char *label) {
    if (*stub_slot != nullptr) {
        return;
    }
    void *stub = shadowhook_hook_sym_name("libart.so", symbol, new_func, orig_func);
    if (stub != nullptr) {
        *stub_slot = stub;
        LOGI("LOCKHOOK", "HOOKED %s via %s", label, symbol);
    }
}

void hook_lock() {
    hook_one_lock("_ZN3art5Mutex13ExclusiveLockEPNS_6ThreadE",
                  reinterpret_cast<void *>(lock_function),
                  reinterpret_cast<void **>(&originalLock),
                  &lockStub,
                  "Mutex::ExclusiveLock");

    // ReaderWriterMutex::ExclusiveLockWithTimeout(Thread*, int64_t, int32_t)
    const char *timeout_symbols[] = {
            "_ZN3art17ReaderWriterMutex24ExclusiveLockWithTimeoutEPNS_6ThreadEli",
            "_ZN3art17ReaderWriterMutex24ExclusiveLockWithTimeoutEPNS_6ThreadExi",
            "_ZN3art5Mutex24ExclusiveLockWithTimeoutEPNS_6ThreadEli",
            "_ZN3art5Mutex24ExclusiveLockWithTimeoutEPNS_6ThreadExi",
    };
    for (const char *sym: timeout_symbols) {
        hook_one_lock(sym,
                      reinterpret_cast<void *>(lock_with_timeout_function),
                      reinterpret_cast<void **>(&originalExclusiveLockWithTimeout),
                      &exclusiveLockWithTimeoutStub,
                      "ExclusiveLockWithTimeout");
    }

    // ReaderWriterMutex::HandleSharedLockContention(Thread*, int32_t)
    const char *contention_symbols[] = {
            "_ZN3art17ReaderWriterMutex26HandleSharedLockContentionEPNS_6ThreadEi",
    };
    for (const char *sym: contention_symbols) {
        hook_one_lock(sym,
                      reinterpret_cast<void *>(shared_lock_contention_function),
                      reinterpret_cast<void **>(&originalHandleSharedLockContention),
                      &handleSharedLockContentionStub,
                      "ReaderWriterMutex::HandleSharedLockContention");
    }

    if (lockStub == nullptr && exclusiveLockWithTimeoutStub == nullptr &&
        handleSharedLockContentionStub == nullptr) {
        LOGI("LOCKHOOK", "NO LOCK SYMBOLS HOOKED");
    }
}

JNIEXPORT jint JNI_OnLoad(JavaVM *vm, void *reserved) {
    shadowhook_init(SHADOWHOOK_MODE_SHARED, true);
    hook_lock();
    return JNI_VERSION_1_6;
}