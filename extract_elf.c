/* Local hdl_dump extension. Distributed under the same GPL terms. */
#include <ctype.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#if defined(_BUILD_WIN32)
#include <io.h>
#define file_open     _open
#define file_write    _write
#define file_close    _close
#define compare_names _strnicmp
#define BINARY_MODE   _O_BINARY
#else
#include <strings.h>
#include <unistd.h>
#define file_open     open
#define file_write    write
#define file_close    close
#define compare_names strncasecmp
#define BINARY_MODE   0
#endif

#include "byteseq.h"
#include "iin_hio.h"
#include "retcodes.h"

typedef struct
{
    u_int32_t lba;
    u_int32_t size;
} iso_extent_t;

static int read_blocks(iin_t *image, u_int32_t lba, u_int32_t count,
                       const char **data, u_int32_t *length)
{
    int result = image->read(image, lba, count, data, length);
    if (result != RET_OK)
        return result;
    if (*length == 0 || *length > count * IIN_SECTOR_SIZE ||
        *length % IIN_SECTOR_SIZE != 0)
        return RET_BAD_ISOFS;
    return RET_OK;
}

static int find_entry(iin_t *image, iso_extent_t directory, const char *name,
                      int is_directory, iso_extent_t *entry)
{
    size_t name_length = strlen(name);
    int has_version = strchr(name, ';') != NULL;
    while (directory.size > 0) {
        const char *data;
        u_int32_t length, offset;
        int result = read_blocks(image, directory.lba++, 1, &data, &length);
        if (result != RET_OK)
            return result;
        if (directory.size < length)
            length = directory.size;
        directory.size -= length;

        for (offset = 0; offset < length;) {
            const unsigned char *record = (const unsigned char *)data + offset;
            unsigned int record_size = record[0];
            const char *entry_name;
            size_t entry_length;
            if (record_size == 0)
                break;
            if (record_size < 34 || record_size > length - offset ||
                record[32] > record_size - 33)
                return RET_BAD_ISOFS;

            entry_name = (const char *)record + 33;
            entry_length = record[32];
            if (!has_version) {
                const char *version = memchr(entry_name, ';', entry_length);
                if (version)
                    entry_length = version - entry_name;
            }
            if (!!(record[25] & 2) == is_directory &&
                entry_length == name_length &&
                compare_names(entry_name, name, name_length) == 0) {
                if ((record[25] & 128) || record[26] || record[27])
                    return RET_BAD_ISOFS; /* unsupported multi-extent/interleaved file */
                entry->lba = get_u32(record + 2) + record[1];
                entry->size = get_u32(record + 10);
                return RET_OK;
            }
            offset += record_size;
        }
    }
    return RET_FILE_NOT_FOUND;
}

static void default_filename(const char *boot_name, char filename[16])
{
    size_t length = strcspn(boot_name, ";");
    if (length == 11 &&
        strspn(boot_name, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz") == 4 &&
        (boot_name[4] == '_' || boot_name[4] == '-') &&
        strspn(boot_name + 5, "0123456789") == 3 && boot_name[8] == '.' &&
        strspn(boot_name + 9, "0123456789") == 2) {
        size_t i;
        for (i = 0; i < length; ++i)
            filename[i] = (char)toupper((unsigned char)boot_name[i]);
        filename[length] = '\0';
    } else {
        strcpy(filename, "boot");
    }
}

static int find_boot_elf(iin_t *image, iso_extent_t *elf, char filename[16])
{
    const char *data;
    u_int32_t length, offset;
    iso_extent_t directory, config;
    char contents[65537];
    char *line;
    int result = read_blocks(image, 16, 1, &data, &length);
    if (result != RET_OK)
        return result;
    if (data[0] != 1 || memcmp(data + 1, "CD001", 5) != 0 ||
        (unsigned char)data[156] < 34)
        return RET_BAD_ISOFS;

    directory.lba = get_u32(data + 158) + (unsigned char)data[157];
    directory.size = get_u32(data + 166);
    result = find_entry(image, directory, "SYSTEM.CNF", 0, &config);
    if (result != RET_OK)
        return result;
    if (config.size == 0 || config.size > 65536)
        return RET_BAD_SYSCNF;

    for (offset = 0; offset < config.size;) {
        result = read_blocks(image, config.lba++, 1, &data, &length);
        if (result != RET_OK)
            return result;
        if (length > config.size - offset)
            length = config.size - offset;
        memcpy(contents + offset, data, length);
        offset += length;
    }
    contents[config.size] = '\0';

    for (line = strtok(contents, "\r\n"); line; line = strtok(NULL, "\r\n")) {
        char *path, *separator;
        line += strspn(line, " \t");
        if (compare_names(line, "BOOT2", 5) != 0)
            continue;
        line += 5 + strspn(line + 5, " \t");
        if (*line != '=')
            continue;
        ++line;
        line += strspn(line, " \t");
        if (compare_names(line, "cdrom0:", 7) && compare_names(line, "cdrom1:", 7) &&
            compare_names(line, "cdrom:", 6))
            return RET_BAD_SYSCNF;
        path = strchr(line, ':') + 1;
        path += strspn(path, "\\/");
        path[strcspn(path, " \t")] = '\0';
        while ((separator = strpbrk(path, "\\/")) != NULL) {
            *separator = '\0';
            result = find_entry(image, directory, path, 1, &directory);
            if (result != RET_OK)
                return result;
            path = separator + 1;
        }
        default_filename(path, filename);
        return *path ? find_entry(image, directory, path, 0, elf) : RET_BAD_SYSCNF;
    }
    return RET_BAD_SYSCNF;
}

static int write_boot_elf(iin_t *image, iso_extent_t elf, const char *output)
{
    const char *data;
    u_int32_t length;
    int file;
    int result = read_blocks(image, elf.lba, 1, &data, &length);
    if (result != RET_OK)
        return result;
    if (elf.size < 4 || memcmp(data, "\x7f"
                                     "ELF",
                               4) != 0) {
        fprintf(stderr, "BOOT2 does not point to an ELF file.\n");
        return RET_NOT_PS_CDVD;
    }

    file = file_open(output, O_WRONLY | BINARY_MODE | O_CREAT | O_EXCL, 0666);
    if (file < 0) {
        perror(output);
        return RET_NOT_ALLOWED;
    }
    while (elf.size != 0) {
        u_int32_t bytes = length < elf.size ? length : elf.size;
        if (file_write(file, data, bytes) != (int)bytes) {
            perror(output);
            result = RET_NOT_ALLOWED;
            break;
        }
        elf.size -= bytes;
        if (elf.size != 0) {
            u_int32_t count = (elf.size - 1) / IIN_SECTOR_SIZE + 1;
            elf.lba += length / IIN_SECTOR_SIZE;
            if (count > IIN_NUM_SECTORS)
                count = IIN_NUM_SECTORS;
            result = read_blocks(image, elf.lba, count, &data, &length);
            if (result != RET_OK)
                break;
        }
    }
    if (file_close(file) != 0) {
        perror(output);
        result = RET_NOT_ALLOWED;
    }
    if (result != RET_OK && remove(output) != 0)
        perror(output);
    return result;
}

int extract_elf(const dict_t *config, const char *device, const char *game,
                const char *output)
{
    char input[4096];
    iin_t *image = NULL;
    int result;
    int length = snprintf(input, sizeof(input), "%s@%s", game, device);
    if (length < 0 || (size_t)length >= sizeof(input) || strchr(game, '@'))
        return RET_BAD_FORMAT;

    result = iin_hio_probe_path_read_only(config, input, &image);
    if (result == RET_OK) {
        iso_extent_t elf;
        char filename[16];
        result = find_boot_elf(image, &elf, filename);
        if (result == RET_OK) {
            if (output == NULL)
                output = filename;
            result = write_boot_elf(image, elf, output);
            if (result == RET_OK)
                printf("Extracted %s\n", output);
        }
        image->close(image);
    }
    return result;
}
