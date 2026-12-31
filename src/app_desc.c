#include "firmware_version.h"

#include "esp_app_desc.h"
#include "sdkconfig.h"

// The record at the start of the firmware file that names it. The dashboard and
// the update check read it. ESP-IDF has one of its own and lets the program
// replace it; scripts/firmware_version.py says why this one does.
const __attribute__((section(".rodata_desc"), used)) esp_app_desc_t esp_app_desc = {
    .magic_word = ESP_APP_DESC_MAGIC_WORD,
    .version = FIRMWARE_VERSION,
    .project_name = "eagleeye",
    .time = __TIME__,
    .date = __DATE__,
    .idf_ver = IDF_VER,
    .min_efuse_blk_rev_full = CONFIG_ESP_EFUSE_BLOCK_REV_MIN_FULL,
    .max_efuse_blk_rev_full = CONFIG_ESP_EFUSE_BLOCK_REV_MAX_FULL,
    .mmu_page_size = 31 - __builtin_clz(CONFIG_MMU_PAGE_SIZE),
    .spi_flash_mode = CONFIG_ESPTOOLPY_FLASHMODE_VAL,
};
_Static_assert(sizeof(FIRMWARE_VERSION) <= sizeof(esp_app_desc.version), "the version is too long for its field");
