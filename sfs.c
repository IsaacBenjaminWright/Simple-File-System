#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <arpa/inet.h>
#include <time.h>

#define SUPERBLOCK_SIZE 512
#define FS_ID_LEN       8
#define DIR_ENTRY_SIZE  64

struct Superblock {
    char     fs_id[FS_ID_LEN + 1]; 
    uint16_t block_size;           
    uint32_t block_count;          
    uint32_t fat_start_block;      
    uint32_t fat_block_count;      
    uint32_t root_dir_start_block; 
    uint32_t root_dir_block_count;
};

// status bits
#define STATUS_IN_USE  0x01
#define STATUS_IS_FILE 0x02
#define STATUS_IS_DIR  0x04

struct DirEntry {
    uint8_t  status;
    uint32_t starting_block;
    uint32_t block_count;
    uint32_t file_size;
    
    uint16_t created_year;
    uint8_t  created_month;
    uint8_t  created_day;
    uint8_t  created_hour;
    uint8_t  created_minute;
    uint8_t  created_second;

    char     filename[32];  // 31 + '\0'
};

// directory helpers
int list_directory(FILE *fp, const struct Superblock *superblock, const char *path);

int read_direntry_at(FILE *fp,const struct Superblock *superblock,uint32_t dir_start_block,uint32_t dir_block_count,uint32_t entry_index,struct DirEntry *out);

void print_direntry(const struct DirEntry *entry);

int resolve_path_to_directory(FILE *fp,const struct Superblock *superblock,const char *path,uint32_t *dir_start_block,uint32_t *dir_block_count);

// path / file helpers
int parse_image_path(const char *fs_path,char *dir_path, size_t dir_path_size,char *filename, size_t filename_size);

int find_file_in_directory(FILE *fp, const struct Superblock *superblock,uint32_t dir_start_block,uint32_t dir_block_count,const char *filename,struct DirEntry *out_entry);

int copy_image_file(FILE *fp, const struct Superblock *superblock,const struct DirEntry *file_entry,const char *host_path);

int read_fat_entry(FILE *fp, const struct Superblock *superblock,uint32_t index, uint32_t *value);

// open
int open_image(const char *path, FILE **fp) {
    *fp = fopen(path, "rb+");
    if (!*fp) {
        perror("fopen");
        return -1;
    }
    return 0;
}

//superblock read
int read_superblock(FILE *fp, struct Superblock *superblock) {
    uint8_t buf[SUPERBLOCK_SIZE];

    if (fseek(fp, 0, SEEK_SET) != 0) {
        perror("fseek");
        return -1;
    }

    size_t read_count = fread(buf, 1, SUPERBLOCK_SIZE, fp);
    if (read_count != SUPERBLOCK_SIZE) {
        fprintf(stderr, "Error: could not read superblock\n");
        return -1;
    }

    memcpy(superblock->fs_id, buf, FS_ID_LEN);
    superblock->fs_id[FS_ID_LEN] = '\0';

    uint16_t temp16;
    uint32_t temp32;

    memcpy(&temp16, buf + 8, sizeof(uint16_t));
    superblock->block_size = ntohs(temp16);

    memcpy(&temp32, buf + 10, sizeof(uint32_t));
    superblock->block_count = ntohl(temp32);

    memcpy(&temp32, buf + 14, sizeof(uint32_t));
    superblock->fat_start_block = ntohl(temp32);

    memcpy(&temp32, buf + 18, sizeof(uint32_t));
    superblock->fat_block_count = ntohl(temp32);

    memcpy(&temp32, buf + 22, sizeof(uint32_t));
    superblock->root_dir_start_block = ntohl(temp32);

    memcpy(&temp32, buf + 26, sizeof(uint32_t));
    superblock->root_dir_block_count = ntohl(temp32);

    return 0;
}

// FAT  counts
int fat_read_counts(FILE *fp,
                    const struct Superblock *superblock,
                    uint32_t *free_blocks,
                    uint32_t *reserved_blocks,
                    uint32_t *allocated_blocks) {
    *free_blocks      = 0;
    *reserved_blocks  = 0;
    *allocated_blocks = 0;

    long fat_offset = (long)superblock->fat_start_block * (long)superblock->block_size;

    if (fseek(fp, fat_offset, SEEK_SET) != 0) {
        perror("fseek FAT");
        return -1;
    }

    for (uint32_t i = 0; i < superblock->block_count; i++) {
        uint32_t be_value;
        size_t read_count = fread(&be_value, sizeof(uint32_t), 1, fp);
        if (read_count != 1) {
            fprintf(stderr, "Error: could not read FAT entry %u\n", i);
            return -1;
        }

        uint32_t value = ntohl(be_value);

        if (value == 0x00000000) {
            (*free_blocks)++;
        } else if (value == 0x00000001) {
            (*reserved_blocks)++;
        } else {
            (*allocated_blocks)++;
        }
    }

    return 0;
}

//directory list
int list_directory(FILE *fp, const struct Superblock *superblock, const char *path) {
    uint32_t dir_start_block;
    uint32_t dir_block_count;

    if (resolve_path_to_directory(fp, superblock, path, &dir_start_block,&dir_block_count) != 0) {
        fprintf(stderr, "Directory not found: %s\n", path);
        return -1;
    }

    uint32_t entries_per_block = superblock->block_size / DIR_ENTRY_SIZE;
    uint32_t total_entries = dir_block_count * entries_per_block;

    for (uint32_t i = 0; i < total_entries; i++) {
        struct DirEntry entry;
        if (read_direntry_at(fp, superblock,
                             dir_start_block, dir_block_count,
                             i, &entry) != 0) {
            fprintf(stderr, "Error reading directory entry %u\n", i);
            return -1;
        }

        if (entry.status & STATUS_IN_USE) {
            print_direntry(&entry);
        }
    }

    return 0;
}

// directory entry read
int read_direntry_at(FILE *fp, const struct Superblock *superblock, uint32_t dir_start_block, uint32_t dir_block_count,
uint32_t entry_index,
struct DirEntry *out) {
    (void)dir_block_count;

    uint32_t entries_per_block = superblock->block_size / DIR_ENTRY_SIZE;
    uint32_t block_offset      = entry_index / entries_per_block;
    uint32_t offset_in_block   = (entry_index % entries_per_block) * DIR_ENTRY_SIZE;

    long byte_offset = (long)(dir_start_block + block_offset) * (long)superblock->block_size
                     + (long)offset_in_block;

    uint8_t buf[DIR_ENTRY_SIZE];

    if (fseek(fp, byte_offset, SEEK_SET) != 0) {
        perror("fseek dir entry");
        return -1;
    }

    size_t read_count = fread(buf, 1, DIR_ENTRY_SIZE, fp);
    if (read_count != DIR_ENTRY_SIZE) {
        fprintf(stderr, "Error: could not read dir entry %u\n", entry_index);
        return -1;
    }

    out->status = buf[0];

    uint32_t temp32;
    memcpy(&temp32, buf +1, sizeof(u_int32_t));
    out->starting_block = ntohl(temp32);

    memcpy(&temp32, buf + 5, sizeof(u_int32_t));
    out->block_count = ntohl(temp32);

    memcpy(&temp32, buf + 9, sizeof(u_int32_t));
    out->file_size = ntohl(temp32);

    uint16_t temp16;
    memcpy(&temp16, buf + 13, sizeof(u_int16_t));
    out->created_year = ntohs(temp16);

    out->created_month = buf[15];
    out->created_day = buf[16];
    out->created_hour = buf[17];
    out->created_minute = buf[18];
    out->created_second = buf[19];

    memcpy(out->filename, buf + 27, 31);
    out->filename[31] = '\0';

    return 0;
}

//directry entry print
void print_direntry(const struct DirEntry *entry) {
    char type;

    if (entry->status & STATUS_IS_DIR) {
        type = 'D';
    } else {
        type = 'F';
    }

    unsigned int size_to_print = (type == 'D') ? 0u : entry->file_size;

    printf("%c %10u %30s %04u/%02u/%02u %02u:%02u:%02u\n",
           type,
           size_to_print,
           entry->filename,
           entry->created_year,
           entry->created_month,
           entry->created_day,
           entry->created_hour,
           entry->created_minute,
           entry->created_second);
}

//path resolve
int resolve_path_to_directory(FILE *fp,const struct Superblock *superblock,const char *path,uint32_t *dir_start_block,uint32_t *dir_block_count) {
    if (strcmp(path, "/") == 0 || path[0] == '\0') {
        *dir_start_block  = superblock->root_dir_start_block;
        *dir_block_count  = superblock->root_dir_block_count;
        return 0;
    }

    char tmp[1024];
    strncpy(tmp, path, sizeof(tmp) - 1);
    tmp[sizeof(tmp) - 1] = '\0';

    char *p = tmp;

    while (*p == '/') {
        p++;
    }

    uint32_t current_start  = superblock->root_dir_start_block;
    uint32_t current_blocks = superblock->root_dir_block_count;

    while (*p != '\0') {
        char name[32];
        size_t name_len = 0;

        while (*p != '/' && *p != '\0' && name_len < sizeof(name) - 1) {
            name[name_len++] = *p;
            p++;
        }
        name[name_len] = '\0';

        while (*p == '/') {
            p++;
        }

        uint32_t entries_per_block = superblock->block_size / DIR_ENTRY_SIZE;
        uint32_t total_entries = current_blocks * entries_per_block;

        int found = 0;
        for (uint32_t i = 0; i < total_entries; i++) {
            struct DirEntry entry;
            if (read_direntry_at(fp, superblock,current_start, current_blocks,i, &entry) != 0) {
                return -1;
                                 }
            if ((entry.status & STATUS_IN_USE) && (entry.status & STATUS_IS_DIR) && strcmp(entry.filename, name) == 0) {
                current_start  = entry.starting_block;
                current_blocks = entry.block_count;
                found = 1;
                break;
            }
        }

        if (!found) {
            return -1;
        }
    }

    *dir_start_block = current_start;
    *dir_block_count = current_blocks;
    return 0;
}

// PAth split
int parse_image_path(const char *fs_path,char *dir_path, size_t dir_path_size,char *filename, size_t filename_size) {


    if (fs_path == NULL || fs_path[0] != '/') {
        return -1;
    }

    const char *last_slash = strrchr(fs_path, '/');
    if (!last_slash) {
        return -1;
    }

    const char *name_part = last_slash + 1;
    if (*name_part == '\0') {
        return -1;
    }

    if (strlen(name_part) >= filename_size) {
        return -1;
    }
    strcpy(filename, name_part);

    if (last_slash == fs_path) {
        if (dir_path_size < 2) return -1;
        dir_path[0] = '/';
        dir_path[1] = '\0';
    } else {
        size_t dir_len = (size_t)(last_slash - fs_path);
        if (dir_len + 1 > dir_path_size) {
            return -1;
        }
        memcpy(dir_path, fs_path, dir_len);
        dir_path[dir_len] = '\0';
    }

    return 0;
}

// file lookup
int find_file_in_directory(FILE *fp, const struct Superblock *superblock,uint32_t dir_start_block,uint32_t dir_block_count,const char *filename,struct DirEntry *out_entry) {
    uint32_t entries_per_block = superblock->block_size / DIR_ENTRY_SIZE;
    uint32_t total_entries = dir_block_count * entries_per_block;

    for (uint32_t i = 0; i < total_entries; i++) {
        struct DirEntry entry;
        if (read_direntry_at(fp, superblock,
                             dir_start_block, dir_block_count,
                             i, &entry) != 0) {
            return -1;
        }

        if ((entry.status & STATUS_IN_USE) &&
            (entry.status & STATUS_IS_FILE) &&
            strcmp(entry.filename, filename) == 0) {
            *out_entry = entry;
            return 0;
        }
    }

    return -1;
}

// FATread
int read_fat_entry(FILE *fp, const struct Superblock *superblock,uint32_t index, uint32_t *value) {

    long fat_offset = (long)superblock->fat_start_block * (long)superblock->block_size;
    long entry_offset = fat_offset + (long)index * 4L;

    if (fseek(fp, entry_offset, SEEK_SET) != 0) {
        perror("fseek FAT entry");
        return -1;
    }

    uint32_t be_value;
    size_t read_count = fread(&be_value, sizeof(uint32_t), 1, fp);
    if (read_count != 1) {
        fprintf(stderr, "Error: could not read FAT entry %u\n", index);
        return -1;
    }

    *value = ntohl(be_value);
    return 0;
}

// img to host copy
int copy_image_file(FILE *fp, const struct Superblock *superblock,const struct DirEntry *file_entry,const char *host_path) {
    FILE *out = fopen(host_path, "wb");
    if (!out) {
        perror("fopen host file");
        return -1;
    }

    uint32_t curr_block = file_entry->starting_block;
    uint32_t bytes_left = file_entry->file_size;
    uint32_t block_size = superblock->block_size;

    if (curr_block == 0 || curr_block >= superblock->block_count) {
        fprintf(stderr, "Invalid starting block for file.\n");
        fclose(out);
        return -1;
    }

    while (bytes_left > 0) {
        long data_offset = (long)curr_block * (long)block_size;
        if (fseek(fp, data_offset, SEEK_SET) != 0) {
            perror("fseek data block");
            fclose(out);
            return -1;
        }

        uint32_t read_size = bytes_left;
        if (read_size > block_size) {
            read_size = block_size;
        }

        uint8_t *buf = malloc(read_size);
        if (!buf) {
            fprintf(stderr, "Out of memory\n");
            fclose(out);
            return -1;
        }

        size_t read_count = fread(buf, 1, read_size, fp);
        if (read_count != read_size) {
            fprintf(stderr, "Error: could not read data for block %u\n", curr_block);
            free(buf);
            fclose(out);
            return -1;
        }

        size_t write_count = fwrite(buf, 1, read_size, out);
        free(buf);
        if (write_count != read_size) {
            fprintf(stderr, "Error: could not write to host file\n");
            fclose(out);
            return -1;
        }

        bytes_left -= read_size;

        if (bytes_left == 0) {
            break;
        }

        uint32_t fat_value;
        if (read_fat_entry(fp, superblock, curr_block, &fat_value) != 0) {
            fclose(out);
            return -1;
        }

        if (fat_value == 0xFFFFFFFF) {
            break;
        }

        curr_block = fat_value;
        if (curr_block == 0 || curr_block >= superblock->block_count) {
            fprintf(stderr, "Invalid FAT chain\n");
            fclose(out);
            return -1;
        }
    }

    fclose(out);
    return 0;
}

//FAT write
int write_fat_entry(FILE *fp, const struct Superblock *superblock,
                    uint32_t index, uint32_t value) {

    long fat_offset = (long)superblock->fat_start_block * (long)superblock->block_size;
    long entry_offset = fat_offset + (long)index * 4L;

    if (fseek(fp, entry_offset, SEEK_SET) != 0) {
        perror("fseek FAT write");
        return -1;
    }

    uint32_t be_value = htonl(value);
    size_t write_count = fwrite(&be_value, sizeof(uint32_t), 1, fp);
    if (write_count != 1) {
        fprintf(stderr, "Error: could not write FAT entry %u\n", index);
        return -1;
    }

    return 0;
}

// free block scan
int find_free_blocks(FILE *fp, const struct Superblock *superblock,
                     uint32_t blocks_needed, uint32_t *out_blocks) {
    uint32_t found_count = 0;

    for (uint32_t i = 0; i < superblock->block_count && found_count < blocks_needed; i++) {
        uint32_t value;
        if (read_fat_entry(fp, superblock, i, &value) != 0) {
            return -1;
        }

        if (value == 0x00000000) {
            out_blocks[found_count++] = i;
        }
    }

    if (found_count < blocks_needed) {
        return -1;
    }

    return 0;
}

//host to image write
int write_file_to_image(FILE *fp, const struct Superblock *superblock,
                        const uint32_t *blocks, uint32_t block_count,
                        FILE *src, uint32_t file_size) {

    uint32_t bytes_left = file_size;
    uint32_t block_size = superblock->block_size;

    for (uint32_t i = 0; i < block_count && bytes_left > 0; i++) {
        uint32_t curr_block = blocks[i];

        long data_offset = (long)curr_block * (long)block_size;
        if (fseek(fp, data_offset, SEEK_SET) != 0) {
            perror("fseek (write_file_to_image)");
            return -1;
        }

        uint32_t write_size = bytes_left;
        if (write_size > block_size) {
            write_size = block_size;
        }

        uint8_t *buf = malloc(write_size);
        if (!buf) {
            fprintf(stderr, "Out of memory\n");
            return -1;
        }

        size_t read_count = fread(buf, 1, write_size, src);
        if (read_count != write_size) {
            fprintf(stderr, "Error: could not read host file\n");
            free(buf);
            return -1;
        }

        size_t write_count = fwrite(buf, 1, write_size, fp);
        free(buf);
        if (write_count != write_size) {
            fprintf(stderr, "Error: could not write block %u to image\n", curr_block);
            return -1;
        }

        bytes_left -= write_size;
    }

    return 0;
}

//free dir slot
int find_free_dir_entry_index(FILE *fp, const struct Superblock *superblock,
                              uint32_t dir_start_block,
                              uint32_t dir_block_count,
                              uint32_t *out_index) {

    uint32_t entries_per_block = superblock->block_size / DIR_ENTRY_SIZE;
    uint32_t total_entries = dir_block_count * entries_per_block;

    for (uint32_t i = 0; i < total_entries; i++) {
        struct DirEntry entry;
        if (read_direntry_at(fp, superblock,
                             dir_start_block,
                             dir_block_count,
                             i, &entry) != 0) {
            return -1;
        }

        if ((entry.status & STATUS_IN_USE) == 0) {
            *out_index = i;
            return 0;
        }
    }

    return -1;
}

// direntry write
int write_direntry_at(FILE *fp,
                      const struct Superblock *superblock,
                      uint32_t dir_start_block,
                      uint32_t dir_block_count,
                      uint32_t entry_index,
                      const struct DirEntry *entry) {

    (void)dir_block_count;

    uint32_t entries_per_block = superblock->block_size / DIR_ENTRY_SIZE;
    uint32_t block_offset      = entry_index / entries_per_block;
    uint32_t offset_in_block   = (entry_index % entries_per_block) * DIR_ENTRY_SIZE;

    long byte_offset = (long)(dir_start_block + block_offset) * (long)superblock->block_size
                     + (long)offset_in_block;

    uint8_t buf[DIR_ENTRY_SIZE];
    memset(buf, 0xFF, sizeof(buf));

    buf[0] = entry->status;

    uint32_t temp32 = htonl(entry->starting_block);
    memcpy(buf + 1, &temp32, 4);

    temp32 = htonl(entry->block_count);
    memcpy(buf + 5, &temp32, 4);

    temp32 = htonl(entry->file_size);
    memcpy(buf + 9, &temp32, 4);

    uint16_t temp16 = htons(entry->created_year);
    memcpy(buf + 13, &temp16, 2);
    buf[15] = entry->created_month;
    buf[16] = entry->created_day;
    buf[17] = entry->created_hour;
    buf[18] = entry->created_minute;
    buf[19] = entry->created_second;

    memcpy(buf + 20, buf + 13, 7);

    size_t name_len = strlen(entry->filename);
    if (name_len > 30) {
        name_len = 30;
    }
    memcpy(buf + 27, entry->filename, name_len);
    buf[27 + name_len] = '\0';

    if (fseek(fp, byte_offset, SEEK_SET) != 0) {
        perror("fseek (write_direntry)");
        return -1;
    }

    size_t write_count = fwrite(buf, 1, DIR_ENTRY_SIZE, fp);
    if (write_count != DIR_ENTRY_SIZE) {
        fprintf(stderr, "Error: write_direntry_at failed index %u\n", entry_index);
        return -1;
    }

    return 0;
}

// diskinfo main 
int diskinfo_main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "Usage: %s <disk_image>\n", argv[0]);
        return 1;
    }

    const char *image_path = argv[1];
    FILE *fp = NULL;

    if (open_image(image_path, &fp) != 0) {
        return 1;
    }

    struct Superblock superblock;
    if (read_superblock(fp, &superblock) != 0) {
        fclose(fp);
        return 1;
    }

    uint32_t free_blocks      = 0;
    uint32_t reserved_blocks  = 0;
    uint32_t allocated_blocks = 0;

    if (fat_read_counts(fp, &superblock,
                        &free_blocks,
                        &reserved_blocks,
                        &allocated_blocks) != 0) {
        fclose(fp);
        return 1;
    }

    printf("Super block information:\n");
    printf("Block size: %u\n", superblock.block_size);
    printf("Block count: %u\n", superblock.block_count);
    printf("FAT starts: %u\n", superblock.fat_start_block);
    printf("FAT blocks: %u\n", superblock.fat_block_count);
    printf("Root directory start: %u\n", superblock.root_dir_start_block);
    printf("Root directory blocks: %u\n", superblock.root_dir_block_count);
    printf("\n");
    printf("FAT information:\n");
    printf("Free Blocks: %u\n", free_blocks);
    printf("Reserved Blocks: %u\n", reserved_blocks);
    printf("Allocated Blocks: %u\n", allocated_blocks);

    fclose(fp);
    return 0;
}

// disklist main
int disklist_main(int argc, char **argv) {
    if (argc !=3) {
        fprintf(stderr, "Usage: %s image path\n", argv[0]);
        return 1;
    }

    const char *image_path = argv[1];
    const char *path = argv[2];

    FILE *fp = NULL;
    if (open_image(image_path, &fp) !=0){
        return 1;
    }

    struct Superblock superblock;
    if (read_superblock(fp, &superblock) !=0){
        fclose(fp);
        return 1;
    }

    if (list_directory(fp, &superblock, path) !=0){
        fclose(fp);
        return 1;
    }

    fclose(fp);
    return 0;
}

// diskget main
int diskget_main(int argc, char **argv) {
    if (argc != 4) {
        fprintf(stderr, "Usage: %s <disk_image> <image_path> <host_file>\n", argv[0]);
        return 1;
    }

    const char *image_path  = argv[1];
    const char *fs_path     = argv[2];
    const char *host_path   = argv[3];

    FILE *fp = NULL;
    if (open_image(image_path, &fp) != 0) {
        return 1;
    }

    struct Superblock superblock;
    if (read_superblock(fp, &superblock) != 0) {
        fclose(fp);
        return 1;
    }

    char dir_path[1024];
    char filename[32];
    if (parse_image_path(fs_path, dir_path, sizeof(dir_path),
                         filename, sizeof(filename)) != 0) {
        fprintf(stderr, "Invalid path: %s\n", fs_path);
        fclose(fp);
        return 1;
    }

    uint32_t dir_start_block;
    uint32_t dir_block_count;
    if (resolve_path_to_directory(fp, &superblock, dir_path,
                                  &dir_start_block,
                                  &dir_block_count) != 0) {
        printf("Requested file %s not found in %s.\n", filename, dir_path);
        fclose(fp);
        return 1;
    }

    struct DirEntry file_entry;
    if (find_file_in_directory(fp, &superblock,
                               dir_start_block, dir_block_count,
                               filename, &file_entry) != 0) {
        printf("Requested file %s not found in %s.\n", filename, dir_path);
        fclose(fp);
        return 1;
    }

    if (copy_image_file(fp, &superblock, &file_entry, host_path) != 0) {
        fclose(fp);
        return 1;
    }

    fclose(fp);
    return 0;
}

// diskput main
int diskput_main(int argc, char **argv) {

    if (argc != 4) {
        fprintf(stderr, "Usage: %s <disk_image> <host_file> <image_path>\n", argv[0]);
        return 1;
    }

    const char *image_path = argv[1];
    const char *host_file  = argv[2];
    const char *fs_path    = argv[3];

    FILE *src = fopen(host_file, "rb");
    if (!src) {
        printf("Source file %s not found.\n", host_file);
        return 1;
    }

    fseek(src, 0, SEEK_END);
    long fsize = ftell(src);
    if (fsize < 0) {
        perror("ftell");
        fclose(src);
        return 1;
    }
    rewind(src);
    uint32_t file_size = (uint32_t)fsize;

    FILE *fp = NULL;
    if (open_image(image_path, &fp) != 0) {
        fclose(src);
        return 1;
    }

    struct Superblock superblock;
    if (read_superblock(fp, &superblock) != 0) {
        fclose(fp);
        fclose(src);
        return 1;
    }

    char dir_path[1024];
    char filename[32];
    if (parse_image_path(fs_path, dir_path, sizeof(dir_path),
                         filename, sizeof(filename)) != 0) {
        fprintf(stderr, "Invalid image path: %s\n", fs_path);
        fclose(src);
        fclose(fp);
        return 1;
    }

    uint32_t dir_start, dir_blocks;
    if (resolve_path_to_directory(fp, &superblock, dir_path,
                                  &dir_start, &dir_blocks) != 0) {
        fprintf(stderr, "Directory %s does not exist (creation not implemented yet).\n",
                dir_path);
        fclose(src);
        fclose(fp);
        return 1;
    }

    uint32_t block_size = superblock.block_size;
    uint32_t blocks_needed = file_size / block_size;
    if (file_size % block_size != 0) {
        blocks_needed++;
    }
    if (blocks_needed == 0) {
        blocks_needed = 1;
    }

    uint32_t *blocks = malloc(sizeof(uint32_t) * blocks_needed);
    if (!blocks) {
        fprintf(stderr, "Out of memory\n");
        fclose(src);
        fclose(fp);
        return 1;
    }

    if (find_free_blocks(fp, &superblock, blocks_needed, blocks) != 0) {
        fprintf(stderr, "Not enough free space.\n");
        free(blocks);
        fclose(src);
        fclose(fp);
        return 1;
    }

    if (write_file_to_image(fp, &superblock, blocks, blocks_needed, src, file_size) != 0) {
        free(blocks);
        fclose(src);
        fclose(fp);
        return 1;
    }

    for (uint32_t i = 0; i < blocks_needed; i++) {
        uint32_t next = (i + 1 < blocks_needed) ? blocks[i + 1] : 0xFFFFFFFF;
        if (write_fat_entry(fp, &superblock, blocks[i], next) != 0) {
            free(blocks);
            fclose(src);
            fclose(fp);
            return 1;
        }
    }

    uint32_t entry_index;
    if (find_free_dir_entry_index(fp, &superblock,
                                  dir_start, dir_blocks,
                                  &entry_index) != 0) {
        fprintf(stderr, "No free directory entries.\n");
        free(blocks);
        fclose(src);
        fclose(fp);
        return 1;
    }

    struct DirEntry new_entry;
    memset(&new_entry, 0, sizeof(new_entry));

    new_entry.status = STATUS_IN_USE | STATUS_IS_FILE;
    new_entry.starting_block = blocks[0];
    new_entry.block_count    = blocks_needed;
    new_entry.file_size      = file_size;

    time_t now = time(NULL);
    struct tm *time_info = localtime(&now);

    if (time_info) {
        new_entry.created_year   = time_info->tm_year + 1900;
        new_entry.created_month  = time_info->tm_mon + 1;
        new_entry.created_day    = time_info->tm_mday;
        new_entry.created_hour   = time_info->tm_hour;
        new_entry.created_minute = time_info->tm_min;
        new_entry.created_second = time_info->tm_sec;
    } else {
        new_entry.created_year   = 2025;
        new_entry.created_month  = 1;
        new_entry.created_day    = 1;
        new_entry.created_hour   = 0;
        new_entry.created_minute = 0;
        new_entry.created_second = 0;
    }

    strncpy(new_entry.filename, filename, sizeof(new_entry.filename) - 1);
    new_entry.filename[sizeof(new_entry.filename) - 1] = '\0';

    if (write_direntry_at(fp, &superblock,
                          dir_start, dir_blocks,
                          entry_index, &new_entry) != 0) {
        free(blocks);
        fclose(src);
        fclose(fp);
        return 1;
    }

    free(blocks);
    fclose(src);
    fclose(fp);
    return 0;
}

// main selector
int main(int argc, char **argv) {
#if defined(DISKINFO)
    return diskinfo_main(argc, argv);
#elif defined(DISKLIST)
    return disklist_main(argc, argv);
#elif defined(DISKGET)
    return diskget_main(argc, argv);
#elif defined(DISKPUT)
    return diskput_main(argc, argv);
#else
#error "No main function specified"
#endif
}