// Build: gcc -O2 -std=c17 -Wall -Wextra mkfs_builder.c -o mkfs_builder
#define _FILE_OFFSET_BITS 64
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <inttypes.h>
#include <errno.h>
#include <time.h>
#include <assert.h>

#define BS 4096u               // block size
#define INODE_SIZE 128u
#define ROOT_INO 1u

uint64_t g_random_seed = 0; // This should be replaced by seed value from the CLI.

// below contains some basic structures you need for your project
// you are free to create more structures as you require

#pragma pack(push, 1)
typedef struct {
    uint32_t magic;               // 0x4D565346
    uint32_t version;             // 1
    uint32_t block_size;          // 4096
    uint64_t total_blocks;        // calculated
    uint64_t inode_count;         // from CLI
    uint64_t inode_bitmap_start;  // block 1
    uint64_t inode_bitmap_blocks; // 1
    uint64_t data_bitmap_start;   // block 2
    uint64_t data_bitmap_blocks;  // 1
    uint64_t inode_table_start;   // block 3
    uint64_t inode_table_blocks;  // calculated
    uint64_t data_region_start;   // after inode table
    uint64_t data_region_blocks;  // remaining blocks
    uint64_t root_inode;          // 1
    uint64_t mtime_epoch;         // build time
    uint32_t flags;               // 0
    
    // THIS FIELD SHOULD STAY AT THE END
    // ALL OTHER FIELDS SHOULD BE ABOVE THIS
    uint32_t checksum;            // crc32(superblock[0..4091])
} superblock_t;
#pragma pack(pop)
_Static_assert(sizeof(superblock_t) == 116, "superblock must fit in one block");

#pragma pack(push,1)
typedef struct {
    uint16_t mode;           // file type and permissions
    uint16_t links;          // number of hard links
    uint32_t uid;            // user ID (0)
    uint32_t gid;            // group ID (0)
    uint64_t size_bytes;     // file size in bytes
    uint64_t atime;          // access time (build time)
    uint64_t mtime;          // modify time (build time)
    uint64_t ctime;          // create time (build time)
    uint32_t direct[12];     // direct block pointers
    uint32_t reserved_0;     // 0
    uint32_t reserved_1;     // 0
    uint32_t reserved_2;     // 0
    uint32_t proj_id;        // group ID (will be set to 1)
    uint32_t uid16_gid16;    // 0
    uint64_t xattr_ptr;      // 0

    // THIS FIELD SHOULD STAY AT THE END
    // ALL OTHER FIELDS SHOULD BE ABOVE THIS
    uint64_t inode_crc;   // low 4 bytes store crc32 of bytes [0..119]; high 4 bytes 0

} inode_t;
#pragma pack(pop)
_Static_assert(sizeof(inode_t)==INODE_SIZE, "inode size mismatch");

#pragma pack(push,1)
typedef struct {
    uint32_t ino;        // inode number
    uint8_t  type;       // file type (1=file, 2=dir)
    char     name[58];   // filename (null-terminated)
    uint8_t  checksum;   // XOR of bytes 0..62
} dirent64_t;
#pragma pack(pop)
_Static_assert(sizeof(dirent64_t)==64, "dirent size mismatch");


// ==========================DO NOT CHANGE THIS PORTION=========================
// These functions are there for your help. You should refer to the specifications to see how you can use them.
// ====================================CRC32====================================
uint32_t CRC32_TAB[256];
void crc32_init(void){
    for (uint32_t i=0;i<256;i++){
        uint32_t c=i;
        for(int j=0;j<8;j++) c = (c&1)?(0xEDB88320u^(c>>1)):(c>>1);
        CRC32_TAB[i]=c;
    }
}
uint32_t crc32(const void* data, size_t n){
    const uint8_t* p=(const uint8_t*)data; uint32_t c=0xFFFFFFFFu;
    for(size_t i=0;i<n;i++) c = CRC32_TAB[(c^p[i])&0xFF] ^ (c>>8);
    return c ^ 0xFFFFFFFFu;
}
// ====================================CRC32====================================

// WARNING: CALL THIS ONLY AFTER ALL OTHER SUPERBLOCK ELEMENTS HAVE BEEN FINALIZED
static uint32_t superblock_crc_finalize(superblock_t *sb) {
    sb->checksum = 0;
    uint32_t s = crc32((void *) sb, BS - 4);
    sb->checksum = s;
    return s;
}

// WARNING: CALL THIS ONLY AFTER ALL OTHER SUPERBLOCK ELEMENTS HAVE BEEN FINALIZED
void inode_crc_finalize(inode_t* ino){
    uint8_t tmp[INODE_SIZE]; memcpy(tmp, ino, INODE_SIZE);
    // zero crc area before computing
    memset(&tmp[120], 0, 8);
    uint32_t c = crc32(tmp, 120);
    ino->inode_crc = (uint64_t)c; // low 4 bytes carry the crc
}

// WARNING: CALL THIS ONLY AFTER ALL OTHER SUPERBLOCK ELEMENTS HAVE BEEN FINALIZED
void dirent_checksum_finalize(dirent64_t* de) {
    const uint8_t* p = (const uint8_t*)de;
    uint8_t x = 0;
    for (int i = 0; i < 63; i++) x ^= p[i];   // covers ino(4) + type(1) + name(58)
    de->checksum = x;
}

// Cleanup function for error handling
void cleanup_resources(uint8_t *inode_bitmap, uint8_t *data_bitmap, FILE *fp) {
    if (inode_bitmap) free(inode_bitmap);
    if (data_bitmap) free(data_bitmap);
    if (fp) fclose(fp);
}

int main(int argc, char *argv[]) {
    crc32_init();
    
    // Parse command line arguments
    char *image_name = NULL;
    uint64_t size_kib = 0;
    uint64_t inode_count = 0;
    
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--image") == 0 && i + 1 < argc) {
            image_name = argv[++i];
        } else if (strcmp(argv[i], "--size-kib") == 0 && i + 1 < argc) {
            size_kib = strtoull(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--inodes") == 0 && i + 1 < argc) {
            inode_count = strtoull(argv[++i], NULL, 10);
        }
    }
    
    // Validate arguments
    if (!image_name || size_kib < 180 || size_kib > 4096 || size_kib % 4 != 0 ||
        inode_count < 128 || inode_count > 512) {
        fprintf(stderr, "Usage: %s --image <filename> --size-kib <180..4096> --inodes <128..512>\n", argv[0]);
        fprintf(stderr, "size-kib must be multiple of 4\n");
        return 1;
    }
    
    // Validate image filename length (reasonable limit)
    if (strlen(image_name) > 255) {
        fprintf(stderr, "Error: Image filename too long (max 255 characters)\n");
        return 1;
    }
    
    // Calculate file system layout
    uint64_t total_blocks = size_kib * 1024 / BS;
    uint64_t inode_table_blocks = (inode_count * INODE_SIZE + BS - 1) / BS;
    uint64_t data_region_start = 3 + inode_table_blocks; // superblock + 2 bitmaps + inode table
    uint64_t data_region_blocks = total_blocks - data_region_start;
    
    // Enhanced validation: ensure sufficient space for minimal file system
    if (data_region_blocks < 1) {
        fprintf(stderr, "Error: Not enough space for data region\n");
        return 1;
    }
    
    // Validate that inode table fits within reasonable bounds
    if (inode_table_blocks > total_blocks / 2) {
        fprintf(stderr, "Error: Inode table too large for file system size\n");
        return 1;
    }
    
    // Get current time with error checking
    time_t now = time(NULL);
    if (now == (time_t)-1) {
        fprintf(stderr, "Error: Failed to get current time\n");
        return 1;
    }
    
    // Create and initialize superblock
    superblock_t sb = {0};
    sb.magic = 0x4D565346;
    sb.version = 1;
    sb.block_size = BS;
    sb.total_blocks = total_blocks;
    sb.inode_count = inode_count;
    sb.inode_bitmap_start = 1;
    sb.inode_bitmap_blocks = 1;
    sb.data_bitmap_start = 2;
    sb.data_bitmap_blocks = 1;
    sb.inode_table_start = 3;
    sb.inode_table_blocks = inode_table_blocks;
    sb.data_region_start = data_region_start;
    sb.data_region_blocks = data_region_blocks;
    sb.root_inode = ROOT_INO;
    sb.mtime_epoch = now;
    sb.flags = 0;
    
    // Create inode and data bitmaps
    uint8_t *inode_bitmap = calloc(BS, 1);
    uint8_t *data_bitmap = calloc(BS, 1);
    FILE *fp = NULL;
    
    if (!inode_bitmap || !data_bitmap) {
        fprintf(stderr, "Error: Memory allocation failed\n");
        cleanup_resources(inode_bitmap, data_bitmap, fp);
        return 1;
    }
    
    // Mark root inode as used (inode 1)
    inode_bitmap[ROOT_INO / 8] |= (1 << (ROOT_INO % 8));
    
    // Mark first data block as used (for root directory)
    data_bitmap[0] = 1;
    
    // Create root inode
    inode_t root_inode = {0};
    root_inode.mode = 0x41ED; // directory with 755 permissions
    root_inode.links = 2;     // . and ..
    root_inode.uid = 0;
    root_inode.gid = 0;
    root_inode.size_bytes = 2 * sizeof(dirent64_t); // . and .. entries
    root_inode.atime = now;
    root_inode.mtime = now;
    root_inode.ctime = now;
    root_inode.direct[0] = data_region_start; // first data block
    for (int i = 1; i < 12; i++) {
        root_inode.direct[i] = 0;
    }
    root_inode.reserved_0 = 0;
    root_inode.reserved_1 = 0;
    root_inode.reserved_2 = 0;
    root_inode.proj_id = 1; // group ID
    root_inode.uid16_gid16 = 0;
    root_inode.xattr_ptr = 0;
    
    // Create root directory entries
    dirent64_t dot_entry = {0};
    dot_entry.ino = ROOT_INO;
    dot_entry.type = 2; // directory
    strcpy(dot_entry.name, ".");
    
    dirent64_t dotdot_entry = {0};
    dotdot_entry.ino = ROOT_INO;
    dotdot_entry.type = 2; // directory
    strcpy(dotdot_entry.name, "..");
    
    // Finalize checksums
    superblock_crc_finalize(&sb);
    inode_crc_finalize(&root_inode);
    dirent_checksum_finalize(&dot_entry);
    dirent_checksum_finalize(&dotdot_entry);
    
    // Write to output file
    fp = fopen(image_name, "wb");
    if (!fp) {
        fprintf(stderr, "Error: Cannot create output file %s: %s\n", image_name, strerror(errno));
        cleanup_resources(inode_bitmap, data_bitmap, fp);
        return 1;
    }
    
    // Write superblock (block 0)
    uint8_t block_buffer[BS] = {0};
    memcpy(block_buffer, &sb, sizeof(sb));
    if (fwrite(block_buffer, BS, 1, fp) != 1) {
        fprintf(stderr, "Error: Failed to write superblock: %s\n", strerror(errno));
        cleanup_resources(inode_bitmap, data_bitmap, fp);
        return 1;
    }
    
    // Write inode bitmap (block 1)
    if (fwrite(inode_bitmap, BS, 1, fp) != 1) {
        fprintf(stderr, "Error: Failed to write inode bitmap: %s\n", strerror(errno));
        cleanup_resources(inode_bitmap, data_bitmap, fp);
        return 1;
    }
    
    // Write data bitmap (block 2)
    if (fwrite(data_bitmap, BS, 1, fp) != 1) {
        fprintf(stderr, "Error: Failed to write data bitmap: %s\n", strerror(errno));
        cleanup_resources(inode_bitmap, data_bitmap, fp);
        return 1;
    }
    
    // Write inode table (blocks 3 to 3 + inode_table_blocks - 1)
    for (uint64_t i = 0; i < inode_table_blocks; i++) {
        memset(block_buffer, 0, BS);
        if (i == 0) {
            // First block contains root inode at position 1 (skip inode 0)
            memcpy(block_buffer + INODE_SIZE, &root_inode, sizeof(root_inode));
        }
        if (fwrite(block_buffer, BS, 1, fp) != 1) {
            fprintf(stderr, "Error: Failed to write inode table block %lu: %s\n", i, strerror(errno));
            cleanup_resources(inode_bitmap, data_bitmap, fp);
            return 1;
        }
    }
    
    // Write data region
    for (uint64_t i = 0; i < data_region_blocks; i++) {
        memset(block_buffer, 0, BS);
        if (i == 0) {
            // First data block contains root directory entries
            memcpy(block_buffer, &dot_entry, sizeof(dot_entry));
            memcpy(block_buffer + sizeof(dot_entry), &dotdot_entry, sizeof(dotdot_entry));
        }
        if (fwrite(block_buffer, BS, 1, fp) != 1) {
            fprintf(stderr, "Error: Failed to write data block %lu: %s\n", i, strerror(errno));
            cleanup_resources(inode_bitmap, data_bitmap, fp);
            return 1;
        }
    }
    
    // Verify file was written correctly
    if (fflush(fp) != 0) {
        fprintf(stderr, "Error: Failed to flush output file: %s\n", strerror(errno));
        cleanup_resources(inode_bitmap, data_bitmap, fp);
        return 1;
    }
    
    fclose(fp);
    free(inode_bitmap);
    free(data_bitmap);
    
    printf("MiniVSFS image '%s' created successfully\n", image_name);
    printf("Size: %lu KiB (%lu blocks)\n", size_kib, total_blocks);
    printf("Inodes: %lu\n", inode_count);
    
    return 0;
}