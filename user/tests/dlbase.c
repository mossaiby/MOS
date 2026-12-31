/* libdlbase.so: a dependency of libdlplug.so (DT_NEEDED), for dltest. */
int dlbase_offset;

__attribute__((constructor)) static void dlbase_init(void) { dlbase_offset = 100; }

int dlbase_add(int a, int b) { return a + b + dlbase_offset; }
