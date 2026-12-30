/* The SPI flash is a file that stays, as flash does: build/flash-<SIM_NAME>.bin,
 * or whatever SIM_FLASH says. Delete it ("hidf erase-flash") for a blank chip. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "esp_private/partition_linux.h"

#define FLASH_SIZE      0x400000
#define TABLE_OFFSET    0x8000
#define TABLE_SIZE      0xc00

void sim_flash_init(void)
{
    esp_partition_file_mmap_ctrl_t *ctrl = esp_partition_get_file_mmap_ctrl_input();
    const char *path = getenv("SIM_FLASH"), *name = getenv("SIM_NAME");
    if (path && *path) {
        snprintf(ctrl->flash_file_name, sizeof(ctrl->flash_file_name), "%s", path);
    } else {
        snprintf(ctrl->flash_file_name, sizeof(ctrl->flash_file_name), BUILD_DIR "/flash-%s.bin",
                 name && *name ? name : "audiohub_sim");
    }

    static uint8_t block[0x10000];
    memset(block, 0xff, sizeof(block));
    int fd = open(ctrl->flash_file_name, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    struct stat st;
    bool ok = fd >= 0 && fstat(fd, &st) == 0;
    if (ok && st.st_size != FLASH_SIZE) {       /* new */
        ok = ftruncate(fd, 0) == 0;
        for (int i = 0; ok && i < FLASH_SIZE; i += sizeof(block)) {
            ok = write(fd, block, sizeof(block)) == sizeof(block);
        }
    }
    /* "Flash" the partition table of this build; everything else stays as it is. */
    int table = open(BUILD_DIR "/partition_table/partition-table.bin", O_RDONLY | O_CLOEXEC);
    ok = ok && table >= 0 && read(table, block, TABLE_SIZE) > 0 &&
         pwrite(fd, block, TABLE_SIZE, TABLE_OFFSET) == TABLE_SIZE;
    if (!ok) {
        fprintf(stderr, "sim: flash image %s: %s\n", ctrl->flash_file_name, strerror(errno));
        exit(1);
    }
    close(table);
    close(fd);
}
