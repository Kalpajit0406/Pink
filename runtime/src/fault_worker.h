#pragma once
// Title-memory worker threads (2.7): which runtime threads the fault handler treats as the title's own.
//
// The vectored fault handler (physical_page_fault, shims/xmem.cpp) answers a fault only when it can tell the
// faulting code is the title's: the faulting PC (or its caller) is in title code. The runtime's own worker
// threads -- the DStorage queue worker and its background preparation work, and the title-texture fill workers
// -- read and write the title's memory on the title's behalf, but they run runtime code, so title_code() does
// not recognise them and their faults on title pages were left to the title (a crash, or a retry in the
// guarded copy) instead of being answered by the handler. A thread sets this flag when it starts doing
// title-memory work; the handler treats a flagged thread's faults on title pages like the title's own.
//
// The flag is thread-local and sticky within a thread: a DStorage threadpool thread keeps it after its work
// item returns, but that only matters if the thread later faults on a title page, which is exactly the case
// the flag exists for. It never authorises a fault outside the title's reservations: the handler still
// requires the faulting address to be in a window, a placeholder, or a DeviceOnly page.
namespace leonida {

// Set by a worker thread that reads or writes title memory on the title's behalf; cleared never (see above).
inline thread_local bool g_title_memory_worker = false;

inline void set_title_memory_worker(bool value = true) { g_title_memory_worker = value; }
inline bool is_title_memory_worker() { return g_title_memory_worker; }

} // namespace leonida
