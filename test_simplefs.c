#include <dirent.h>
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
    struct dirent *entry;
    int processed = 0;
    
    if (!dir) {
        fprintf(stderr, "Error: cannot open %s\n", mp);
        return 1;
    }
    
    while ((entry = readdir(dir)) != NULL) {
        char filepath[4096];
        char wbuf[32], rbuf[32];
        char header[8];
        int expected_val, written_len, fd;
        ssize_t bytes_read;
        int saved_pos = 0, is_empty = 1;
        
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, ".."))
            continue;
        
        snprintf(filepath, sizeof(filepath), "%s/%s", mp, entry->d_name);
        
        if (write_mode) {
            expected_val = rand() % 10000;
            written_len = snprintf(wbuf, sizeof(wbuf), "%d\n", expected_val);
        } else {
            expected_val = 0;
            written_len = 8;
        }
        
        fd = open(filepath, write_mode ? O_RDWR : O_RDONLY);
        if (fd < 0) {
            closedir(dir);
            return 1;
        }
        
        if (write_mode) {
            if (write(fd, wbuf, written_len) != written_len) {
                close(fd);
                closedir(dir);
                return 1;
            }
        }
        
        if (!write_mode) {
            while ((bytes_read = read(fd, rbuf, sizeof(rbuf))) > 0) {
                for (int i = 0; i < bytes_read; i++) {
                    if (saved_pos < 8)
                        header[saved_pos++] = rbuf[i];
                    if (rbuf[i])
                        is_empty = 0;
                }
            }
            printf("%s: read bytes:", entry->d_name);
            for (int i = 0; i < saved_pos; i++)
                printf(" %02x", (unsigned char)header[i]);
            if (is_empty)
                printf(" empty");
            printf("\n");
            close(fd);
            processed++;
            continue;
        }
        
        lseek(fd, 0, SEEK_SET);
        memset(rbuf, 0, sizeof(rbuf));
        bytes_read = read(fd, rbuf, written_len);
        
        if (bytes_read != written_len) {
            close(fd);
            closedir(dir);
            return 1;
        }
        close(fd);
        
        if (verify_mode) {
            if (memcmp(wbuf, rbuf, written_len)) {
                printf("%s: wrote %d, read %s\n", 
                       entry->d_name, expected_val, rbuf);
                closedir(dir);
                return 1;
            }
        }
        
        if (write_mode) {
            rbuf[written_len - 1] = '\0';
            printf("%s: wrote %d, read %s\n",
                   entry->d_name, expected_val, rbuf);
        }
        processed++;
    }
    
    closedir(dir);
    printf("checked files: %d\n", processed);
    return 0;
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
    struct simplefs_ioctl_hash_entry *entries;
    struct simplefs_ioctl_hashes req;
    int fd, capacity = 10000;
    
    entries = calloc(capacity, sizeof(*entries));
    if (!entries)
        return 1;
    
    req.entries = (uintptr_t)entries;
    req.capacity = capacity;
    req.count = 0;
    
    fd = open(mp, O_RDONLY);
    if (fd < 0) {
        free(entries);
        return 1;
    }
    
    ioctl(fd, SIMPLEFS_IOCTL_HASHES, &req);
    close(fd);
    
    for (__u32 i = 0; i < req.count && i < req.capacity; i++) {
        printf("%s: sector=%llu sectors=%u hash=0x%08x\n",
               entries[i].name,
               (unsigned long long)entries[i].start_sector,
               entries[i].sectors,
               entries[i].hash);
    }
    
    free(entries);
    return 0;
}

static int display_mapping(const char *mp, const char *fname)
{
    struct simplefs_ioctl_mapping map = {0};
    int fd;
    
    snprintf(map.name, sizeof(map.name), "%s", fname);
    
    fd = open(mp, O_RDONLY);
    if (fd < 0)
        return 1;
    
    ioctl(fd, SIMPLEFS_IOCTL_MAPPING, &map);
    close(fd);
    
    printf("%s: sector=%llu sectors=%u\n",
           map.name,
           (unsigned long long)map.start_sector,
           map.sectors);
    return 0;
}

static int exec_simple_ioctl(const char *mp, unsigned long cmd)
{
    int fd = open(mp, O_RDONLY);
    if (fd < 0)
        return 1;
    ioctl(fd, cmd);
    close(fd);
    return 0;
}

int main(int argc, char **argv)
{
    const char *mountpoint;
    
    if (argc < 2) {
        fprintf(stderr, "Usage: %s <mountpoint> [command] [args]\n", argv[0]);
        return 1;
    }
    
    mountpoint = argv[1];
    srand(time(NULL));
    
    if (argc == 2)
        return run_full_test(mountpoint);
    
    if (!strcmp(argv[2], "write"))
        return write_to_files(mountpoint);
    if (!strcmp(argv[2], "read"))
        return read_from_files(mountpoint);
    if (!strcmp(argv[2], "zero"))
        return exec_simple_ioctl(mountpoint, SIMPLEFS_IOCTL_ZERO);
    if (!strcmp(argv[2], "erase"))
        return exec_simple_ioctl(mountpoint, SIMPLEFS_IOCTL_ERASE);
    if (!strcmp(argv[2], "hashes"))
        return display_hashes(mountpoint);
    if (!strcmp(argv[2], "mapping") && argc > 3)
        return display_mapping(mountpoint, argv[3]);
    
    fprintf(stderr, "Unknown command: %s\n", argv[2]);
    return 1;
}