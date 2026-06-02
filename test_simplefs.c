#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>
#include "simplefs.h"

static int process_files(const char *mp, int write_mode, int verify_mode)
{
    DIR *dir = opendir(mp);
    if (!dir) {
        fprintf(stderr, "Error: cannot open directory %s: %s\n", mp, strerror(errno));
        return 1;
    }

    struct dirent *entry;
    int processed = 0;
    int errors = 0;

    while ((entry = readdir(dir)) != NULL) {
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, ".."))
            continue;

        char filepath[4096];
        int path_len = snprintf(filepath, sizeof(filepath), "%s/%s", mp, entry->d_name);
        if (path_len < 0 || path_len >= (int)sizeof(filepath)) {
            fprintf(stderr, "Warning: path too long for %s/%s, skipping\n", mp, entry->d_name);
            continue;
        }

        int fd = open(filepath, write_mode ? O_RDWR : O_RDONLY);
        if (fd < 0) {
            fprintf(stderr, "Error: cannot open %s: %s\n", filepath, strerror(errno));
            errors++;
            continue;
        }

        if (write_mode) {
            int expected_val = rand() % 10000;
            char wbuf[32];
            int written_len = snprintf(wbuf, sizeof(wbuf), "%d\n", expected_val);

            ssize_t wret = write(fd, wbuf, written_len);
            if (wret != written_len) {
                fprintf(stderr, "Error: write failed for %s (wrote %zd of %d): %s\n",
                        entry->d_name, wret, written_len, strerror(errno));
                errors++;
                close(fd);
                continue;
            }

            if (verify_mode) {
                lseek(fd, 0, SEEK_SET);
                char rbuf[32] = {0};
                ssize_t rret = read(fd, rbuf, written_len);
                if (rret != written_len) {
                    fprintf(stderr, "Error: read failed for %s (read %zd of %d): %s\n",
                            entry->d_name, rret, written_len, strerror(errno));
                    errors++;
                } else if (memcmp(wbuf, rbuf, written_len) != 0) {
                    fprintf(stderr, "Error: verification failed for %s: wrote '%s', read '%s'\n",
                            entry->d_name, wbuf, rbuf);
                    errors++;
                } else {
                    rbuf[written_len - 1] = '\0';
                    printf("%s: wrote %d, read %s\n", entry->d_name, expected_val, rbuf);
                }
            }
        } else {
            unsigned char rbuf[8];
            ssize_t rret = read(fd, rbuf, sizeof(rbuf));
            if (rret < 0) {
                fprintf(stderr, "Error: read failed for %s: %s\n", entry->d_name, strerror(errno));
                errors++;
            } else {
                printf("%s: read %zd bytes:", entry->d_name, rret);
                int is_empty = 1;
                for (ssize_t i = 0; i < rret; i++) {
                    printf(" %02x", rbuf[i]);
                    if (rbuf[i] != 0) is_empty = 0;
                }
                if (is_empty && rret > 0) printf(" (empty)");
                printf("\n");
            }
        }

        close(fd);
        processed++;
    }

    closedir(dir);
    printf("checked files: %d, errors: %d\n", processed, errors);
    return errors > 0 ? 1 : 0;
}

static int run_full_test(const char *mp) {
    return process_files(mp, 1, 1);
}

static int write_to_files(const char *mp) {
    return process_files(mp, 1, 0);
}

static int read_from_files(const char *mp) {
    return process_files(mp, 0, 0);
}

static int display_hashes(const char *mp)
{
    int capacity = 10000;
    struct simplefs_ioctl_hash_entry *entries = calloc(capacity, sizeof(*entries));
    if (!entries) {
        fprintf(stderr, "Error: cannot allocate memory for hash entries\n");
        return 1;
    }

    struct simplefs_ioctl_hashes req;
    req.entries = (__u64)(uintptr_t)entries;
    req.capacity = capacity;
    req.count = 0;

    int fd = open(mp, O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "Error: cannot open %s: %s\n", mp, strerror(errno));
        free(entries);
        return 1;
    }

    int ret = ioctl(fd, SIMPLEFS_IOCTL_HASHES, &req);
    close(fd);

    if (ret < 0) {
        fprintf(stderr, "Error: ioctl HASHES failed: %s\n", strerror(errno));
        free(entries);
        return 1;
    }

    for (__u32 i = 0; i < req.count && i < req.capacity; i++) {
        printf("%s: sector=%llu sectors=%u hash=0x%08x\n",
               entries[i].name,
               (unsigned long long)entries[i].start_sector,
               entries[i].sectors,
               entries[i].hash);
    }
    printf("Total files with hashes: %u\n", req.count);

    free(entries);
    return 0;
}

static int display_mapping(const char *mp, const char *fname)
{
    struct simplefs_ioctl_mapping map = {0};
    snprintf(map.name, sizeof(map.name), "%s", fname);

    int fd = open(mp, O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "Error: cannot open %s: %s\n", mp, strerror(errno));
        return 1;
    }

    int ret = ioctl(fd, SIMPLEFS_IOCTL_MAPPING, &map);
    close(fd);

    if (ret < 0) {
        fprintf(stderr, "Error: ioctl MAPPING failed for %s: %s\n", fname, strerror(errno));
        return 1;
    }

    printf("%s: sector=%llu sectors=%u\n",
           map.name,
           (unsigned long long)map.start_sector,
           map.sectors);
    return 0;
}

static int exec_simple_ioctl(const char *mp, unsigned long cmd, const char *cmd_name)
{
    int fd = open(mp, O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "Error: cannot open %s: %s\n", mp, strerror(errno));
        return 1;
    }

    int ret = ioctl(fd, cmd);
    close(fd);

    if (ret < 0) {
        fprintf(stderr, "Error: ioctl %s failed: %s\n", cmd_name, strerror(errno));
        return 1;
    }

    printf("Command '%s' executed successfully\n", cmd_name);
    return 0;
}

static void print_usage(const char *prog) {
    fprintf(stderr, "Usage: %s <mountpoint> [command] [args]\n", prog);
    fprintf(stderr, "Commands:\n");
    fprintf(stderr, "  (no command)       - Full test: write random numbers and verify\n");
    fprintf(stderr, "  write              - Write random numbers to all files\n");
    fprintf(stderr, "  read               - Read and display first bytes of all files\n");
    fprintf(stderr, "  zero               - Zero out all files (ioctl)\n");
    fprintf(stderr, "  erase              - Erase filesystem (ioctl)\n");
    fprintf(stderr, "  hashes             - Get hashes of all files (ioctl)\n");
    fprintf(stderr, "  mapping <filename> - Get sector mapping for a specific file (ioctl)\n");
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        print_usage(argv[0]);
        return 1;
    }

    const char *mountpoint = argv[1];
    srand(time(NULL));

    if (argc == 2)
        return run_full_test(mountpoint);

    const char *cmd = argv[2];

    if (!strcmp(cmd, "write"))
        return write_to_files(mountpoint);
    if (!strcmp(cmd, "read"))
        return read_from_files(mountpoint);
    if (!strcmp(cmd, "zero"))
        return exec_simple_ioctl(mountpoint, SIMPLEFS_IOCTL_ZERO, "zero");
    if (!strcmp(cmd, "erase"))
        return exec_simple_ioctl(mountpoint, SIMPLEFS_IOCTL_ERASE, "erase");
    if (!strcmp(cmd, "hashes"))
        return display_hashes(mountpoint);
    if (!strcmp(cmd, "mapping")) {
        if (argc < 4) {
            fprintf(stderr, "Error: 'mapping' command requires a filename argument\n");
            print_usage(argv[0]);
            return 1;
        }
        return display_mapping(mountpoint, argv[3]);
    }

    fprintf(stderr, "Error: unknown command '%s'\n", cmd);
    print_usage(argv[0]);
    return 1;
}