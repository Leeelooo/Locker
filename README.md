# Locker

An Android debugging tool that hooks into ART's internal mutex operations to capture and log thread stack traces during lock acquisition. Useful for diagnosing lock contention, deadlocks, and threading issues in the Android runtime.

## How It Works

Locker uses [shadowhook](https://github.com/bytedance/android-inline-hook) to intercept ART lock functions at runtime, then captures full native backtraces with demangled C++ symbols whenever a mutex is acquired.

**Hooked functions:**
- `Mutex::ExclusiveLock()`
- `Mutex::ExclusiveLockWithTimeout()`
- `ReaderWriterMutex::HandleSharedLockContention()`

**For each lock event, it logs:**
- Thread metadata (thin lock ID, native TID, thread name)
- Full native stack trace with demangled symbols and library offsets

### Log Output

```
I/LOCKHOOK: Mutex::ExclusiveLock thread=0x7ab2c4f400 thin_id=12 art_name=main native_tid=1234 native_name=main
  N#0 pc=0x7ab2c4f400 /apex/com.android.art/lib64/libart.so (art::Mutex::ExclusiveLock+0x120)
  N#1 pc=0x7ab2c5a000 /apex/com.android.art/lib64/libart.so (art::ScopedObjectAccess::ScopedObjectAccess+0x40)
  ...
```
