#define _FILE_OFFSET_BITS 64
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>
#include <errno.h>
#include <time.h>
#include <assert.h>
#include <sys/stat.h>

#define BS 4096u
#define INODE_SIZE 128u
#define ROOT_INO 1u
#define DIRECT_MAX 12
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
// static uint32_t superblock_crc_finalize(superblock_t *sb) {
//     sb->checksum = 0;
//     uint32_t s = crc32((void *) sb, BS - 4);
//     sb->checksum = s;
//     return s;
// }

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

int main(int argc, char *argv[]) {
    crc32_init();
    
    // Parse command line arguments
    char *input_image = NULL;
    char *output_image = NULL;
    char *file_to_add = NULL;
    
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--input") == 0 && i + 1 < argc) {
            input_image = argv[++i];
        } else if (strcmp(argv[i], "--output") == 0 && i + 1 < argc) {
            output_image = argv[++i];
        } else if (strcmp(argv[i], "--file") == 0 && i + 1 < argc) {
            file_to_add = argv[++i];
        }
    }
    
    // Validate arguments
    if (!input_image || !output_image || !file_to_add) {
        fprintf(stderr, "Usage: %s --input <input.img> --output <output.img> --file <filename>\n", argv[0]);
        return 1;
    }
    
    // Check if file to add exists
    FILE *file_fp = fopen(file_to_add, "rb");
    if (!file_fp) {
        fprintf(stderr, "Error: Cannot open file '%s'\n", file_to_add);
        return 1;
    }
    
    // Get file size
    fseek(file_fp, 0, SEEK_END);
    long file_size = ftell(file_fp);
    fseek(file_fp, 0, SEEK_SET);
    
    if (file_size < 0) {
        fprintf(stderr, "Error: Cannot determine file size\n");
        fclose(file_fp);
        return 1;
    }
    
    // Read file content
    uint8_t *file_content = malloc(file_size);
    if (!file_content) {
        fprintf(stderr, "Error: Memory allocation failed\n");
        fclose(file_fp);
        return 1;
    }
    
    if (fread(file_content, 1, file_size, file_fp) != (size_t)file_size) {
        fprintf(stderr, "Error: Cannot read file content\n");
        free(file_content);
        fclose(file_fp);
        return 1;
    }
    fclose(file_fp);
    
    // Open input image
    FILE *input_fp = fopen(input_image, "rb");
    if (!input_fp) {
        fprintf(stderr, "Error: Cannot open input image '%s'\n", input_image);
        free(file_content);
        return 1;
    }
    
    // Read superblock
    superblock_t sb;
    if (fread(&sb, sizeof(sb), 1, input_fp) != 1) {
        fprintf(stderr, "Error: Cannot read superblock\n");
        free(file_content);
        fclose(input_fp);
        return 1;
    }
    
    // Validate superblock
    if (sb.magic != 0x4D565346) {
        fprintf(stderr, "Error: Invalid file system magic\n");
        free(file_content);
        fclose(input_fp);
        return 1;
    }
    
    // Calculate blocks needed for file
    uint64_t blocks_needed = (file_size + BS - 1) / BS;
    
    // Read bitmaps
    uint8_t *inode_bitmap = malloc(BS);
    uint8_t *data_bitmap = malloc(BS);
    
    if (!inode_bitmap || !data_bitmap) {
        fprintf(stderr, "Error: Memory allocation failed\n");
        free(file_content);
        fclose(input_fp);
        free(inode_bitmap);
        free(data_bitmap);
        return 1;
    }
    
    fseek(input_fp, sb.inode_bitmap_start * BS, SEEK_SET);
    fread(inode_bitmap, BS, 1, input_fp);
    
    fseek(input_fp, sb.data_bitmap_start * BS, SEEK_SET);
    fread(data_bitmap, BS, 1, input_fp);
    
    // Find free inode
    uint64_t free_inode = 0;
    for (uint64_t i = 2; i <= sb.inode_count; i++) { // Skip 0 and 1
        if (!(inode_bitmap[i / 8] & (1 << (i % 8)))) {
            free_inode = i;
            break;
        }
    }
    
    if (free_inode == 0) {
        fprintf(stderr, "Error: No free inodes available\n");
        free(file_content);
        free(inode_bitmap);
        free(data_bitmap);
        fclose(input_fp);
        return 1;
    }
    
    // Find free data blocks
    uint64_t *free_blocks = malloc(blocks_needed * sizeof(uint64_t));
    if (!free_blocks) {
        fprintf(stderr, "Error: Memory allocation failed\n");
        free(file_content);
        free(inode_bitmap);
        free(data_bitmap);
        fclose(input_fp);
        return 1;
    }
    
    uint64_t found_blocks = 0;
    for (uint64_t i = 0; i < sb.data_region_blocks && found_blocks < blocks_needed; i++) {
        if (!(data_bitmap[i / 8] & (1 << (i % 8)))) {
            free_blocks[found_blocks++] = i;
        }
    }
    
    if (found_blocks < blocks_needed) {
        fprintf(stderr, "Error: Not enough free data blocks (need %lu, found %lu)\n", 
                blocks_needed, found_blocks);
        free(file_content);
        free(inode_bitmap);
        free(data_bitmap);
        free(free_blocks);
        fclose(input_fp);
        return 1;
    }
    
    // Mark inode and data blocks as used
    inode_bitmap[free_inode / 8] |= (1 << (free_inode % 8));
    for (uint64_t i = 0; i < blocks_needed; i++) {
        data_bitmap[free_blocks[i] / 8] |= (1 << (free_blocks[i] % 8));
    }
    
    // Create new inode
    time_t now = time(NULL);
    inode_t new_inode = {0};
    new_inode.mode = 0x81A4; // regular file with 644 permissions
    new_inode.links = 1;
    new_inode.uid = 0;
    new_inode.gid = 0;
    new_inode.size_bytes = file_size;
    new_inode.atime = now;
    new_inode.mtime = now;
    new_inode.ctime = now;
    
    // Set direct block pointers
    for (uint64_t i = 0; i < blocks_needed && i < 12; i++) {
        new_inode.direct[i] = sb.data_region_start + free_blocks[i];
    }
    
    new_inode.proj_id = 1;
    inode_crc_finalize(&new_inode);
    
    // Create directory entry for the new file
    dirent64_t new_entry = {0};
    new_entry.ino = free_inode;
    new_entry.type = 1; // regular file
    strncpy(new_entry.name, file_to_add, 57);
    new_entry.name[57] = '\0';
    dirent_checksum_finalize(&new_entry);
    
    // Read root inode to update it
    inode_t root_inode;
    fseek(input_fp, (sb.inode_table_start * BS) + (ROOT_INO * INODE_SIZE), SEEK_SET);
    fread(&root_inode, sizeof(root_inode), 1, input_fp);
    
    // Update root inode
    root_inode.links++;
    root_inode.size_bytes += sizeof(dirent64_t);
    root_inode.mtime = now;
    inode_crc_finalize(&root_inode);
    
    // Copy input to output
    fseek(input_fp, 0, SEEK_END);
    long image_size = ftell(input_fp);
    fseek(input_fp, 0, SEEK_SET);
    
    uint8_t *image_data = malloc(image_size);
    if (!image_data) {
        fprintf(stderr, "Error: Memory allocation failed\n");
        free(file_content);
        free(inode_bitmap);
        free(data_bitmap);
        free(free_blocks);
        fclose(input_fp);
        return 1;
    }
    
    fread(image_data, image_size, 1, input_fp);
    fclose(input_fp);
    
    // Update image data
    memcpy(image_data + sb.inode_bitmap_start * BS, inode_bitmap, BS);
    memcpy(image_data + sb.data_bitmap_start * BS, data_bitmap, BS);
    memcpy(image_data + (sb.inode_table_start * BS) + (ROOT_INO * INODE_SIZE), &root_inode, sizeof(root_inode));
    memcpy(image_data + (sb.inode_table_start * BS) + (free_inode * INODE_SIZE), &new_inode, sizeof(new_inode));
    
    // Add directory entry to root directory
    uint64_t root_data_block = sb.data_region_start * BS;
    memcpy(image_data + root_data_block + root_inode.size_bytes - sizeof(dirent64_t), &new_entry, sizeof(new_entry));
    
    // Write file data
    for (uint64_t i = 0; i < blocks_needed; i++) {
        uint64_t block_offset = (sb.data_region_start + free_blocks[i]) * BS;
        uint64_t data_offset = i * BS;
        uint64_t copy_size = (data_offset + BS > (uint64_t)file_size) ? file_size - data_offset : BS;
        memcpy(image_data + block_offset, file_content + data_offset, copy_size);
    }
    
    // Write output image
    FILE *output_fp = fopen(output_image, "wb");
    if (!output_fp) {
        fprintf(stderr, "Error: Cannot create output image '%s'\n", output_image);
        free(file_content);
        free(inode_bitmap);
        free(data_bitmap);
        free(free_blocks);
        free(image_data);
        return 1;
    }
    
    fwrite(image_data, image_size, 1, output_fp);
    fclose(output_fp);
    
    printf("File '%s' added to file system successfully\n", file_to_add);
    printf("Output saved to '%s'\n", output_image);
    
    // Cleanup
    free(file_content);
    free(inode_bitmap);
    free(data_bitmap);
    free(free_blocks);
    free(image_data);
    
    return 0;
}
