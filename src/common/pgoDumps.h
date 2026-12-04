#ifndef KYTY_COMMON_PGO_DUMPS_H_
#define KYTY_COMMON_PGO_DUMPS_H_

#if defined(KYTY_PGO_GENERATE)
namespace Common {

// The profile runtime writes its counters only at a normal exit, but the timing harness stops the
// emulator with TerminateProcess. With KYTY_PGO_FILE=<file.profraw>, a thread writes them every
// KYTY_PGO_DUMP_SECONDS (default 20) to <file>.tmp and renames that over <file>, so the file always
// holds the last complete dump.
// Call once the guest address space is reserved: the thread's stack must not land in it.
void StartPgoDumps();

} // namespace Common
#endif

#endif /* KYTY_COMMON_PGO_DUMPS_H_ */
