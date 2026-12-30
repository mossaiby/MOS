// POSIX record locks (fs/flock.cpp).
#pragma once
#include "fs/file.h"

namespace fs {
// F_GETLK, F_SETLK or F_SETLKW for the current process; *fl in and (F_GETLK) out. 0 or -errno.
int record_lock(File* f, int cmd, mos_flock* fl);
// The process closed a descriptor of f, or exits: its locks on f (or on every file) go.
void locks_file_closed(int pid, File* f);
void locks_process_exit(int pid);
}
