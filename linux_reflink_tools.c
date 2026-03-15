/* 
### Compile
gcc -std=c99 linux_reflink_tools.c -o linux_reflink_tools

### Run
./linux_reflink_tools gen [size_mb]          # generate 1.txt & 2.txt with identical content (default 10MB)
./linux_reflink_tools check [file1] [file2]  # check if two files share extents (default: 1.txt & 2.txt)
./linux_reflink_tools reflink [src] [dst]    # reflink src into dst via FIDEDUPERANGE (default: 1.txt -> 2.txt)
./linux_reflink_tools test [size_mb]         # run full test: gen -> check -> reflink -> check

### Test
./linux_reflink_tools test        # expected output:
                                  #   [1/4] Generating files ...
                                  #   [2/4] Check before reflink => NO
                                  #   [3/4] Reflinking ...
                                  #   [4/4] Check after  reflink => YES
*/

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <time.h>
#include <sys/ioctl.h>
#include <linux/fiemap.h>
#include <linux/fs.h>

// Fetch all extents of a file via FIEMAP ioctl.
// Returns number of extents (>=0), or -1 on error.
// *out is heap-allocated by this function; caller must free().
static int get_extents(int fd, struct fiemap_extent **out) {
    // Phase 1: query actual extent count (fm_extent_count=0)
    struct fiemap fm0 = {
        .fm_start        = 0,
        .fm_length       = ~0ULL,
        .fm_flags        = FIEMAP_FLAG_SYNC,
        .fm_extent_count = 0,
    };
    if (ioctl(fd, FS_IOC_FIEMAP, &fm0) < 0) {
        perror("ioctl FIEMAP (count)");
        return -1;
    }

    int count = (int)fm0.fm_mapped_extents;

    // Phase 2: allocate exact size and fetch extents
    size_t alloc_size = sizeof(struct fiemap) + count * sizeof(struct fiemap_extent);
    struct fiemap *fm = calloc(1, alloc_size);
    if (!fm) { perror("calloc"); return -1; }

    fm->fm_start        = 0;
    fm->fm_length       = ~0ULL;
    fm->fm_flags        = FIEMAP_FLAG_SYNC;
    fm->fm_extent_count = count;

    if (ioctl(fd, FS_IOC_FIEMAP, fm) < 0) {
        perror("ioctl FIEMAP (fetch)");
        free(fm);
        return -1;
    }

    // Copy extents out and return
    struct fiemap_extent *extents = malloc(count * sizeof(struct fiemap_extent));
    if (!extents) { perror("malloc"); free(fm); return -1; }
    memcpy(extents, fm->fm_extents, count * sizeof(struct fiemap_extent));
    free(fm);

    *out = extents;
    return count;
}

// Check if two extents are identical in physical disk space
static int extents_equal(const struct fiemap_extent *a, const struct fiemap_extent *b) {
    return a->fe_physical == b->fe_physical && a->fe_length == b->fe_length;
}

// Generate two identical files filled with random content.
// size_mb: file size in MB.
static int cmd_gen(int size_mb) {
    long file_size = (long)size_mb * 1024 * 1024;
    int  buf_size  = 1024 * 1024;  // write 1MB per chunk

    unsigned char *buf = malloc(file_size);
    if (!buf) { perror("malloc"); return 1; }

    srand((unsigned int)time(NULL));
    for (long i = 0; i < file_size; i++)
        buf[i] = (unsigned char)(rand() & 0xFF);

    const char *files[] = {"1.txt", "2.txt"};
    for (int f = 0; f < 2; f++) {
        FILE *fp = fopen(files[f], "wb");
        if (!fp) { perror(files[f]); free(buf); return 1; }

        long written = 0;
        while (written < file_size) {
            int chunk = (file_size - written) < buf_size
                        ? (int)(file_size - written) : buf_size;
            if ((int)fwrite(buf + written, 1, chunk, fp) != chunk) {
                perror("fwrite"); fclose(fp); free(buf); return 1;
            }
            written += chunk;
        }
        fflush(fp);
        fclose(fp);
        printf("Written: %s (%d MB)\n", files[f], size_mb);
    }

    free(buf);
    printf("Done. 1.txt and 2.txt have identical content.\n");
    return 0;
}

// Reflink (dedupe) src into dst using FIDEDUPERANGE ioctl.
// Both files must have identical content in the specified range.
// Returns 0 on success, -1 on error.
static int cmd_reflink(const char *src_path, const char *dst_path) {
    // Get source file size
    int src_fd = open(src_path, O_RDONLY);
    if (src_fd < 0) { perror("open src"); return -1; }

    off_t src_size = lseek(src_fd, 0, SEEK_END);
    if (src_size < 0) { perror("lseek"); close(src_fd); return -1; }

    // dst must be opened O_RDWR for FIDEDUPERANGE
    int dst_fd = open(dst_path, O_RDWR);
    if (dst_fd < 0) { perror("open dst"); close(src_fd); return -1; }

    // Build FIDEDUPERANGE request: one destination
    size_t req_size = sizeof(struct file_dedupe_range)
                    + sizeof(struct file_dedupe_range_info);
    struct file_dedupe_range *req = calloc(1, req_size);
    if (!req) { perror("calloc"); close(src_fd); close(dst_fd); return -1; }

    req->src_offset    = 0;
    req->src_length    = (uint64_t)src_size;
    req->dest_count    = 1;
    req->info[0].dest_fd     = dst_fd;
    req->info[0].dest_offset = 0;

    printf("Reflinking: %s -> %s (%lld bytes)\n",
           src_path, dst_path, (long long)src_size);

    if (ioctl(src_fd, FIDEDUPERANGE, req) < 0) {
        perror("ioctl FIDEDUPERANGE");
        free(req); close(src_fd); close(dst_fd);
        return -1;
    }

    // Check per-destination status
    int ret = 0;
    switch (req->info[0].status) {
        case FILE_DEDUPE_RANGE_SAME:
            printf("OK: extents are now shared (reflinked).\n");
            break;
        case FILE_DEDUPE_RANGE_DIFFERS:
            fprintf(stderr, "FAILED: file contents differ, cannot dedupe.\n");
            ret = -1;
            break;
        default:
            fprintf(stderr, "FAILED: status=%d errno=%d\n",
                    req->info[0].status, req->info[0].status);
            ret = -1;
            break;
    }

    free(req);
    close(src_fd);
    close(dst_fd);
    return ret;
}

// Check if two files share physical extents (reflink detection).
// Returns 0 if YES (reflinked), 1 if NO, -1 on error.
static int cmd_check(const char *path1, const char *path2) {
    int fd1 = open(path1, O_RDONLY);
    if (fd1 < 0) { perror("open file1"); return -1; }

    int fd2 = open(path2, O_RDONLY);
    if (fd2 < 0) { perror("open file2"); close(fd1); return -1; }

    struct fiemap_extent *ext1 = NULL, *ext2 = NULL;
    int n1 = get_extents(fd1, &ext1);
    int n2 = get_extents(fd2, &ext2);
    close(fd1);
    close(fd2);

    if (n1 < 0 || n2 < 0) {
        free(ext1); free(ext2);
        return -1;
    }

    // Print extents side by side
    printf("extents: file1=%d  file2=%d\n", n1, n2);

    for (int i = 0; i < n1; i++)
        printf("  f1[%d] phys=%#llx len=%#llx flags=%#x%s\n", i,
            (unsigned long long)ext1[i].fe_physical,
            (unsigned long long)ext1[i].fe_length,
            ext1[i].fe_flags,
            (ext1[i].fe_flags & FIEMAP_EXTENT_DATA_INLINE) ? " (INLINE)" : "");

    for (int i = 0; i < n2; i++)
        printf("  f2[%d] phys=%#llx len=%#llx flags=%#x%s\n", i,
            (unsigned long long)ext2[i].fe_physical,
            (unsigned long long)ext2[i].fe_length,
            ext2[i].fe_flags,
            (ext2[i].fe_flags & FIEMAP_EXTENT_DATA_INLINE) ? " (INLINE)" : "");

    // Inline extents have no reflink semantics — physical addr is inside inode
    for (int i = 0; i < n1; i++) {
        if (ext1[i].fe_flags & FIEMAP_EXTENT_DATA_INLINE) {
            printf("NO (file1 extent[%d] is INLINE, reflink not applicable)\n", i);
            free(ext1); free(ext2);
            return 1;
        }
    }
    for (int i = 0; i < n2; i++) {
        if (ext2[i].fe_flags & FIEMAP_EXTENT_DATA_INLINE) {
            printf("NO (file2 extent[%d] is INLINE, reflink not applicable)\n", i);
            free(ext1); free(ext2);
            return 1;
        }
    }

    if (n1 != n2) {
        printf("NO (extent count: %d vs %d)\n", n1, n2);
        free(ext1); free(ext2);
        return 1;
    }

    for (int i = 0; i < n1; i++) {
        if (!extents_equal(&ext1[i], &ext2[i])) {
            printf("NO (extent[%d]: %#llx/%#llx vs %#llx/%#llx)\n", i,
                (unsigned long long)ext1[i].fe_physical,
                (unsigned long long)ext1[i].fe_length,
                (unsigned long long)ext2[i].fe_physical,
                (unsigned long long)ext2[i].fe_length);
            free(ext1); free(ext2);
            return 1;
        }
    }

    free(ext1); free(ext2);
    printf("YES (%d extents)\n", n1);
    return 0;
}

// Run a full test sequence: gen -> check -> reflink -> check.
// size_mb: file size in MB (default 10).
static int cmd_test(int size_mb) {
    printf("=== [1/4] Generating 1.txt and 2.txt (%d MB) ===\n", size_mb);
    if (cmd_gen(size_mb) != 0) {
        fprintf(stderr, "cmd_gen failed\n");
        return -1;
    }

    printf("\n=== [2/4] Check before reflink ===\n");
    cmd_check("1.txt", "2.txt");

    printf("\n=== [3/4] Reflinking 1.txt -> 2.txt via FIDEDUPERANGE ===\n");
    if (cmd_reflink("1.txt", "2.txt") != 0) {
        fprintf(stderr, "cmd_reflink failed\n");
        return -1;
    }

    printf("\n=== [4/4] Check after reflink ===\n");
    cmd_check("1.txt", "2.txt");

    printf("\n=== Test done ===\n");
    return 0;
}

int main(int argc, char *argv[]) {
    // Sub-command: gen [size_mb]
    if (argc >= 2 && strcmp(argv[1], "gen") == 0) {
        int size_mb = (argc >= 3) ? atoi(argv[2]) : 10;
        if (size_mb <= 0) { fprintf(stderr, "size_mb must be > 0\n"); return 1; }
        return cmd_gen(size_mb);
    }

    // Sub-command: reflink <src> <dst>
    if (argc >= 2 && strcmp(argv[1], "reflink") == 0) {
        if (argc != 4) {
            fprintf(stderr, "Usage: %s reflink <src> <dst>\n", argv[0]);
            return 1;
        }
        int r = cmd_reflink(argv[2], argv[3]);
        return (r < 0) ? 1 : 0;
    }

    // Sub-command: test [size_mb]
    if (argc >= 2 && strcmp(argv[1], "test") == 0) {
        int size_mb = (argc >= 3) ? atoi(argv[2]) : 10;
        if (size_mb <= 0) { fprintf(stderr, "size_mb must be > 0\n"); return 1; }
        int r = cmd_test(size_mb);
        return (r < 0) ? 1 : 0;
    }

    if (argc != 3) {
        fprintf(stderr, "Usage:\n");
        fprintf(stderr, "  %s <file1> <file2>          check if files share extents\n", argv[0]);
        fprintf(stderr, "  %s gen [size_mb]            generate 1.txt & 2.txt (default 10MB)\n", argv[0]);
        fprintf(stderr, "  %s reflink <src> <dst>      reflink src into dst via FIDEDUPERANGE\n", argv[0]);
        fprintf(stderr, "  %s test [size_mb]           run full test: gen->check->reflink->check\n", argv[0]);
        return 1;
    }

    int ret = cmd_check(argv[1], argv[2]);
    return (ret < 0) ? 1 : ret;
}