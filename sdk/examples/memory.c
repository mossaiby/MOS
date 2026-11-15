/* Memory allocation: malloc/realloc/free and page mappings via mos_mmap. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <mos/mos.h>

int main(void) {
    mos_sysinfo before, after;
    mos_get_sysinfo(&before);
    size_t n = 1000;
    int* v = malloc(n * sizeof(int));
    for (size_t i = 0; i < n; i++) v[i] = (int)(i * i);
    v = realloc(v, 100000 * sizeof(int));
    printf("v[999] = %d\n", v[999]);
    free(v);

    size_t big = 8u << 20;
    unsigned char* p = mos_mmap(big, MOS_PROT_READ | MOS_PROT_WRITE);
    memset(p, 0xAB, big);
    mos_get_sysinfo(&after);
    printf("mapped 8 MiB; free memory %lu -> %lu KiB\n", (unsigned long)(before.free_mem >> 10),
           (unsigned long)(after.free_mem >> 10));
    mos_munmap(p, big);
    return 0;
}
