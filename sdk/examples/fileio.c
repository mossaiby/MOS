/* File access: create, write, append, read back, list a directory, delete. */
#include <stdio.h>
#include <string.h>
#include <dirent.h>
#include <unistd.h>
#include <sys/stat.h>

int main(void) {
    mkdir("/tmp/files-demo", 0755);
    FILE* f = fopen("/tmp/files-demo/notes.txt", "w");
    if (!f) { perror("fopen"); return 1; }
    fprintf(f, "first line\n");
    fclose(f);
    f = fopen("/tmp/files-demo/notes.txt", "a");
    fprintf(f, "second line\n");
    fclose(f);

    char line[128];
    f = fopen("/tmp/files-demo/notes.txt", "r");
    while (fgets(line, sizeof line, f)) printf("read: %s", line);
    fclose(f);

    struct stat st;
    stat("/tmp/files-demo/notes.txt", &st);
    printf("size: %ld bytes\n", (long)st.st_size);

    DIR* d = opendir("/tmp/files-demo");
    struct dirent* e;
    while ((e = readdir(d))) printf("entry: %s\n", e->d_name);
    closedir(d);

    unlink("/tmp/files-demo/notes.txt");
    rmdir("/tmp/files-demo");
    printf("fileio demo done\n");
    return 0;
}
