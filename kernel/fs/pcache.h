// Page cache for MAP_SHARED file mappings (pcache.cpp). A file system that supports it sets
// File::cache_dev / cache_ino on its regular files and calls pcache_write, pcache_read and
// pcache_truncate from its write, read and truncate paths.
#pragma once
#include <stdint.h>
#include <stddef.h>

namespace fs {

struct File;

struct pcache_stats {
    uint64_t pages; // cached now
    uint64_t fills; // pages read from a file
    uint64_t hits;  // faults that found their page cached
    uint64_t unmapped; // of pages, those no mapping holds (kept for the next mapping)
    uint64_t dropped;  // pages dropped (memory short, too many unmapped, file gone)
};

// The frame of page idx of f, read from the file if not cached, with one reference for the
// caller (dropped by mm::free_page, e.g. when the mapping goes). 0 or a negative error.
int pcache_get(File* f, uint64_t idx, uint64_t* frame);
// n bytes at off were written to the file: update the cached pages.
void pcache_write(void* dev, uint64_t ino, uint64_t off, const void* buf, size_t n);
// n bytes at off were read from the file into buf: replace them with cached contents.
void pcache_read(void* dev, uint64_t ino, uint64_t off, void* buf, size_t n);
// The file's size became size: cached bytes past it become zeros.
void pcache_truncate(void* dev, uint64_t ino, uint64_t size);
// A mapping went: trim unmapped pages beyond an eighth of memory.
void pcache_prune();
// Memory is short: drop up to want unmapped pages, the least recently used first. Returns
// how many were freed.
uint64_t pcache_shrink(uint64_t want);
// The file may be gone (it lost a name, or its last open after that): drop its unmapped pages.
void pcache_forget(void* dev, uint64_t ino);
// Write-back age: when a mapping's change to page idx was first seen (set to now if it was
// clean); pcache_cleaned after it was written back.
uint64_t pcache_dirty_since(void* dev, uint64_t ino, uint64_t idx, uint64_t now);
void pcache_cleaned(void* dev, uint64_t ino, uint64_t idx);
void pcache_info(pcache_stats* out);

} // namespace fs
