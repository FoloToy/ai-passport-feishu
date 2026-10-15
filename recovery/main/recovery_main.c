#include "bsp_display.h"

#include "esp_log.h"
#include "esp_flash.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "host/ble_gap.h"
#include "host/ble_gatt.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "lvgl.h"
#include "mbedtls/md5.h"
#include "mbedtls/sha256.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "nvs_flash.h"
#include "os/os_mbuf.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static const char *TAG = "ble_recovery";
static const char *DEVICE_NAME = "AI-Passport-OTA";

#define PARTITION_TABLE_OFFSET 0x8000
#define PARTITION_TABLE_SIZE   0x0C00
#define PARTITION_SECTOR_SIZE  0x1000
#define CARDID_OFFSET          0x356000
#define CARDID_SIZE            0x4000
#define CARDID_END             (CARDID_OFFSET + CARDID_SIZE)
#define RECOVERY_OFFSET        0x700000
#define RECOVERY_SIZE          0x100000
#define FLASH_SIZE             0x800000

enum {
    CMD_START = 0x01,
    CMD_FINISH = 0x02,
    CMD_ABORT = 0x03,
    CMD_REBOOT = 0x04,
    CMD_STATUS = 0x05,
    CMD_SECTION = 0x06,
    CMD_SECTION_FINISH = 0x07,
};

enum {
    OTA_IDLE = 0,
    OTA_RECEIVING = 1,
    OTA_VERIFYING = 2,
    OTA_READY = 3,
    OTA_ERROR = 4,
};

enum {
    ERR_NONE = 0,
    ERR_COMMAND = 1,
    ERR_SIZE = 2,
    ERR_OFFSET = 3,
    ERR_FLASH = 4,
    ERR_HASH = 5,
    ERR_IMAGE = 6,
};

typedef struct {
    uint8_t state;
    uint8_t error;
    uint16_t reserved;
    uint32_t received;
    uint32_t total;
} __attribute__((packed)) ota_status_packet_t;

static uint8_t s_addr_type;
static uint16_t s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
static uint16_t s_status_handle;
static volatile uint8_t s_state = OTA_IDLE;
static volatile uint8_t s_error = ERR_NONE;
static volatile uint32_t s_received;
static volatile uint32_t s_total;
static mbedtls_sha256_context s_sha;
static uint8_t s_expected_sha[32];
static bool s_session_active;
static bool s_section_active;
static bool s_partition_table_committed;
static uint8_t s_section_kind;
static uint32_t s_section_address;
static uint32_t s_section_size;
static uint32_t s_section_received;
static mbedtls_sha256_context s_section_sha;
static uint8_t s_section_expected_sha[32];
static uint8_t s_partition_table[PARTITION_TABLE_SIZE];
static uint32_t s_last_notified;
static lv_obj_t *s_status_label;

static uint32_t read_le32(const uint8_t *data)
{
    return (uint32_t)data[0] | ((uint32_t)data[1] << 8) |
           ((uint32_t)data[2] << 16) | ((uint32_t)data[3] << 24);
}

static uint16_t read_le16(const uint8_t *data)
{
    return (uint16_t)data[0] | ((uint16_t)data[1] << 8);
}

static bool label_equals(const uint8_t *entry, const char *expected)
{
    char label[17] = { 0 };
    memcpy(label, entry + 12, 16);
    return strcmp(label, expected) == 0;
}

static bool ranges_overlap(uint32_t left, uint32_t left_size,
                           uint32_t right, uint32_t right_size)
{
    return left < right + right_size && right < left + left_size;
}

static bool validate_partition_table(void)
{
    bool found_md5 = false;
    bool found_cardid = false;
    bool found_recovery = false;
    bool found_main_app = false;

    for (size_t cursor = 0; cursor + 32 <= sizeof(s_partition_table); cursor += 32) {
        const uint8_t *entry = s_partition_table + cursor;
        uint16_t magic = read_le16(entry);
        if (magic == 0xEBEB) {
            uint8_t digest[16];
            if (mbedtls_md5(s_partition_table, cursor, digest) != 0 ||
                memcmp(digest, entry + 16, sizeof(digest)) != 0) {
                ESP_LOGE(TAG, "partition table MD5 mismatch");
                return false;
            }
            found_md5 = true;
            break;
        }
        if (magic != 0x50AA) {
            ESP_LOGE(TAG, "partition table terminates before MD5 at 0x%x", (unsigned)cursor);
            return false;
        }

        uint8_t type = entry[2];
        uint8_t subtype = entry[3];
        uint32_t offset = read_le32(entry + 4);
        uint32_t size = read_le32(entry + 8);
        if (size == 0 || offset >= FLASH_SIZE || size > FLASH_SIZE - offset) {
            ESP_LOGE(TAG, "invalid partition bounds at 0x%x", (unsigned)cursor);
            return false;
        }

        bool is_cardid = label_equals(entry, "cardid");
        if (is_cardid) {
            if (type != 1 || subtype != 2 || offset != CARDID_OFFSET || size != CARDID_SIZE) {
                ESP_LOGE(TAG, "cardid must remain at 0x%x+0x%x", CARDID_OFFSET, CARDID_SIZE);
                return false;
            }
            found_cardid = true;
        } else if (ranges_overlap(offset, size, CARDID_OFFSET, CARDID_SIZE)) {
            ESP_LOGE(TAG, "partition overlaps protected cardid range");
            return false;
        }

        bool is_recovery = label_equals(entry, "recovery");
        if (is_recovery) {
            if (type != 0 || subtype != 0x20 || offset != RECOVERY_OFFSET || size != RECOVERY_SIZE) {
                ESP_LOGE(TAG, "invalid permanent recovery entry");
                return false;
            }
            found_recovery = true;
        } else if (ranges_overlap(offset, size, RECOVERY_OFFSET, RECOVERY_SIZE)) {
            ESP_LOGE(TAG, "partition overlaps permanent recovery");
            return false;
        }
        if (type == 0 && subtype != 0x20 && offset >= 0x10000 && offset < CARDID_OFFSET) {
            found_main_app = true;
        }
    }

    if (!found_md5 || !found_cardid || !found_recovery || !found_main_app) {
        ESP_LOGE(TAG, "partition table missing md5=%d cardid=%d recovery=%d app=%d",
                 found_md5, found_cardid, found_recovery, found_main_app);
        return false;
    }
    return true;
}

static ota_status_packet_t current_status(void)
{
    return (ota_status_packet_t) {
        .state = s_state,
        .error = s_error,
        .received = s_received,
        .total = s_total,
    };
}

static void notify_status(void)
{
    if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE || !s_status_handle) return;
    ota_status_packet_t status = current_status();
    struct os_mbuf *om = ble_hs_mbuf_from_flat(&status, sizeof(status));
    if (om) ble_gatts_notify_custom(s_conn_handle, s_status_handle, om);
}

static void set_error(uint8_t error)
{
    s_state = OTA_ERROR;
    s_error = error;
    notify_status();
}

static void abort_session(void)
{
    if (s_session_active) mbedtls_sha256_free(&s_sha);
    if (s_section_active) mbedtls_sha256_free(&s_section_sha);
    s_session_active = false;
    s_section_active = false;
    s_partition_table_committed = false;
    s_received = 0;
    s_total = 0;
    s_last_notified = 0;
    s_error = ERR_NONE;
    s_state = OTA_IDLE;
}

static int start_session(const uint8_t *data, uint16_t length)
{
    if (length != 37) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    uint32_t total = read_le32(data + 1);
    if (total < 33 || total > 0x6F7000) {
        set_error(ERR_SIZE);
        return 0;
    }
    abort_session();
    s_total = total;
    memcpy(s_expected_sha, data + 5, 32);
    mbedtls_sha256_init(&s_sha);
    mbedtls_sha256_starts(&s_sha, 0);
    s_session_active = true;
    s_state = OTA_RECEIVING;
    s_error = ERR_NONE;
    notify_status();
    ESP_LOGI(TAG, "Install plan receiving %lu bytes", (unsigned long)total);
    return 0;
}

static int start_section(const uint8_t *data, uint16_t length)
{
    if (length != 46) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    if (!s_session_active || s_section_active) { set_error(ERR_COMMAND); return 0; }
    uint8_t kind = data[1];
    uint32_t address = read_le32(data + 2);
    uint32_t size = read_le32(data + 6);
    uint32_t erase_size = read_le32(data + 10);
    if (kind > 2 || (address & 0xFFF) || (erase_size & 0xFFF) || erase_size == 0 || size > erase_size ||
        address < PARTITION_TABLE_OFFSET || address >= RECOVERY_OFFSET ||
        erase_size > RECOVERY_OFFSET - address ||
        (kind == 2 && (address != PARTITION_TABLE_OFFSET || erase_size != PARTITION_SECTOR_SIZE ||
                       size != PARTITION_TABLE_SIZE)) ||
        (kind != 2 && ranges_overlap(address, erase_size, CARDID_OFFSET, CARDID_SIZE))) {
        set_error(ERR_SIZE);
        return 0;
    }
    if (kind == 2) {
        memset(s_partition_table, 0xFF, sizeof(s_partition_table));
    } else {
        esp_err_t err = esp_flash_erase_region(esp_flash_default_chip, address, erase_size);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "erase 0x%lx+0x%lx: %s", (unsigned long)address, (unsigned long)erase_size, esp_err_to_name(err));
            set_error(ERR_FLASH);
            return 0;
        }
    }
    s_section_kind = kind;
    s_section_address = address;
    s_section_size = size;
    s_section_received = 0;
    memcpy(s_section_expected_sha, data + 14, 32);
    mbedtls_sha256_init(&s_section_sha);
    mbedtls_sha256_starts(&s_section_sha, 0);
    s_section_active = true;
    notify_status();
    return 0;
}

static int finish_section(void)
{
    if (!s_section_active || s_section_received != s_section_size) { set_error(ERR_SIZE); return 0; }
    uint8_t actual_sha[32];
    mbedtls_sha256_finish(&s_section_sha, actual_sha);
    mbedtls_sha256_free(&s_section_sha);
    s_section_active = false;
    if (memcmp(actual_sha, s_section_expected_sha, sizeof(actual_sha)) != 0) { set_error(ERR_HASH); return 0; }
    if (s_section_kind == 2) {
        if (!validate_partition_table()) { set_error(ERR_IMAGE); return 0; }
        esp_err_t err = esp_flash_erase_region(esp_flash_default_chip,
                                               PARTITION_TABLE_OFFSET,
                                               PARTITION_SECTOR_SIZE);
        if (err == ESP_OK) {
            err = esp_flash_write(esp_flash_default_chip, s_partition_table,
                                  PARTITION_TABLE_OFFSET, sizeof(s_partition_table));
        }
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "commit partition table: %s", esp_err_to_name(err));
            set_error(ERR_FLASH);
            return 0;
        }
        s_partition_table_committed = true;
        ESP_LOGI(TAG, "partition table committed with protected cardid");
    }
    notify_status();
    return 0;
}

static void restart_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(1300));
    esp_restart();
}

static int finish_session(void)
{
    if (!s_session_active || s_section_active || s_received != s_total || !s_partition_table_committed) {
        set_error(ERR_SIZE);
        return 0;
    }
    s_state = OTA_VERIFYING;
    notify_status();
    uint8_t actual_sha[32];
    mbedtls_sha256_finish(&s_sha, actual_sha);
    mbedtls_sha256_free(&s_sha);
    if (memcmp(actual_sha, s_expected_sha, sizeof(actual_sha)) != 0) {
        s_session_active = false;
        set_error(ERR_HASH);
        return 0;
    }
    s_session_active = false;
    s_state = OTA_READY;
    s_error = ERR_NONE;
    notify_status();
    xTaskCreate(restart_task, "ota_restart", 2048, NULL, 5, NULL);
    return 0;
}

static int control_access(uint16_t conn_handle, uint16_t attr_handle,
                          struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;
    uint16_t length = OS_MBUF_PKTLEN(ctxt->om);
    uint8_t data[48];
    if (length == 0 || length > sizeof(data) || ble_hs_mbuf_to_flat(ctxt->om, data, sizeof(data), NULL) != 0) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    switch (data[0]) {
    case CMD_START: return start_session(data, length);
    case CMD_FINISH: return finish_session();
    case CMD_ABORT: abort_session(); notify_status(); return 0;
    case CMD_REBOOT: xTaskCreate(restart_task, "ota_restart", 2048, NULL, 5, NULL); return 0;
    case CMD_STATUS: notify_status(); return 0;
    case CMD_SECTION: return start_section(data, length);
    case CMD_SECTION_FINISH: return finish_section();
    default: set_error(ERR_COMMAND); return 0;
    }
}

static int data_access(uint16_t conn_handle, uint16_t attr_handle,
                       struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;
    uint16_t length = OS_MBUF_PKTLEN(ctxt->om);
    // ATT MTU can be up to 517. Leave room for the four-byte application
    // offset header plus a full negotiated write value.
    uint8_t data[520];
    if (length <= 4 || length > sizeof(data) || ble_hs_mbuf_to_flat(ctxt->om, data, sizeof(data), NULL) != 0) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    if (!s_session_active || !s_section_active || s_state != OTA_RECEIVING) {
        set_error(ERR_COMMAND);
        return 0;
    }
    uint32_t offset = read_le32(data);
    uint32_t payload_size = length - 4;
    if (offset != s_section_received || payload_size > s_section_size - s_section_received) {
        set_error(ERR_OFFSET);
        return 0;
    }
    esp_err_t err = ESP_OK;
    if (s_section_kind == 2) {
        memcpy(s_partition_table + s_section_received, data + 4, payload_size);
    } else {
        err = esp_flash_write(esp_flash_default_chip, data + 4,
                              s_section_address + s_section_received, payload_size);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_write: %s", esp_err_to_name(err));
        set_error(ERR_FLASH);
        return 0;
    }
    mbedtls_sha256_update(&s_sha, data + 4, payload_size);
    mbedtls_sha256_update(&s_section_sha, data + 4, payload_size);
    s_section_received += payload_size;
    s_received += payload_size;
    if (s_received == s_total || s_received - s_last_notified >= 16384) {
        s_last_notified = s_received;
        notify_status();
    }
    return 0;
}

static int status_access(uint16_t conn_handle, uint16_t attr_handle,
                         struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;
    ota_status_packet_t status = current_status();
    return os_mbuf_append(ctxt->om, &status, sizeof(status)) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}

static const struct ble_gatt_svc_def GATT_SERVICES[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = BLE_UUID16_DECLARE(0xFFF0),
        .characteristics = (struct ble_gatt_chr_def[]) {
            { .uuid = BLE_UUID16_DECLARE(0xFFF1), .access_cb = control_access, .flags = BLE_GATT_CHR_F_WRITE },
            { .uuid = BLE_UUID16_DECLARE(0xFFF2), .access_cb = data_access, .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP },
            { .uuid = BLE_UUID16_DECLARE(0xFFF3), .access_cb = status_access, .val_handle = &s_status_handle,
              .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY },
            { 0 },
        },
    },
    { 0 },
};

static int gap_event(struct ble_gap_event *event, void *arg);

static int advertise(void)
{
    struct ble_hs_adv_fields fields = { 0 };
    const ble_uuid16_t service_uuid = BLE_UUID16_INIT(0xFFF0);
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    fields.name = (const uint8_t *)DEVICE_NAME;
    fields.name_len = strlen(DEVICE_NAME);
    fields.name_is_complete = 1;
    fields.uuids16 = (ble_uuid16_t *)&service_uuid;
    fields.num_uuids16 = 1;
    fields.uuids16_is_complete = 1;
    int rc = ble_gap_adv_set_fields(&fields);
    if (rc != 0) return rc;
    struct ble_gap_adv_params params = { 0 };
    params.conn_mode = BLE_GAP_CONN_MODE_UND;
    params.disc_mode = BLE_GAP_DISC_MODE_GEN;
    return ble_gap_adv_start(s_addr_type, NULL, BLE_HS_FOREVER, &params, gap_event, NULL);
}

static int gap_event(struct ble_gap_event *event, void *arg)
{
    (void)arg;
    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (event->connect.status == 0) {
            s_conn_handle = event->connect.conn_handle;
            notify_status();
        } else {
            advertise();
        }
        break;
    case BLE_GAP_EVENT_DISCONNECT:
        s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
        advertise();
        break;
    case BLE_GAP_EVENT_ADV_COMPLETE:
        advertise();
        break;
    case BLE_GAP_EVENT_MTU:
        ESP_LOGI(TAG, "MTU %u", event->mtu.value);
        break;
    default:
        break;
    }
    return 0;
}

static void on_sync(void)
{
    if (ble_hs_util_ensure_addr(0) == 0 && ble_hs_id_infer_auto(0, &s_addr_type) == 0) {
        advertise();
    }
}

static void host_task(void *arg)
{
    (void)arg;
    nimble_port_run();
    nimble_port_freertos_deinit();
}

static void ui_tick(lv_timer_t *timer)
{
    (void)timer;
    if (!s_status_label) return;
    if (s_state == OTA_RECEIVING && s_total) {
        unsigned percent = (unsigned)((uint64_t)s_received * 100 / s_total);
        lv_label_set_text_fmt(s_status_label, "RECEIVING\n\n%u%%\n\n%lu / %lu KB",
                              percent, (unsigned long)(s_received / 1024), (unsigned long)(s_total / 1024));
    } else if (s_state == OTA_VERIFYING) {
        lv_label_set_text(s_status_label, "VERIFYING\n\nPlease wait");
    } else if (s_state == OTA_READY) {
        lv_label_set_text(s_status_label, "UPDATE COMPLETE\n\nRestarting...");
    } else if (s_state == OTA_ERROR) {
        lv_label_set_text_fmt(s_status_label, "UPDATE FAILED\n\nError %u\nReconnect to retry", s_error);
    } else if (s_conn_handle != BLE_HS_CONN_HANDLE_NONE) {
        lv_label_set_text(s_status_label, "CONNECTED\n\nChoose a play\nin the mini program");
    } else {
        lv_label_set_text(s_status_label, "READY\n\nOpen AI Passport\nmini program");
    }
}

static void init_ui(void)
{
    if (bsp_display_init() != ESP_OK || !bsp_lvgl_init()) return;
    bsp_display_backlight(75);
    if (!bsp_lvgl_lock(1000)) return;
    lv_obj_t *screen = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(screen, lv_color_hex(0x0C0C0D), 0);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);
    lv_obj_t *title = lv_label_create(screen);
    lv_label_set_text(title, "AI PASSPORT");
    lv_obj_set_style_text_color(title, lv_color_hex(0x20E47C), 0);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_20, 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 28);
    lv_obj_t *subtitle = lv_label_create(screen);
    lv_label_set_text(subtitle, "BLUETOOTH RECOVERY");
    lv_obj_set_style_text_color(subtitle, lv_color_hex(0x7564FF), 0);
    lv_obj_align(subtitle, LV_ALIGN_TOP_MID, 0, 57);
    s_status_label = lv_label_create(screen);
    lv_obj_set_width(s_status_label, 205);
    lv_obj_set_style_text_align(s_status_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(s_status_label, lv_color_hex(0xF5F6F2), 0);
    lv_obj_set_style_text_font(s_status_label, &lv_font_montserrat_14, 0);
    lv_obj_align(s_status_label, LV_ALIGN_CENTER, 0, 15);
    lv_label_set_text(s_status_label, "READY");
    lv_obj_t *tip = lv_label_create(screen);
    lv_label_set_text(tip, "Keep power connected during update");
    lv_obj_set_style_text_color(tip, lv_color_hex(0x9B9C9E), 0);
    lv_obj_align(tip, LV_ALIGN_BOTTOM_MID, 0, -23);
    lv_timer_create(ui_tick, 250, NULL);
    lv_screen_load(screen);
    bsp_lvgl_unlock();
}

void app_main(void)
{
    init_ui();
    esp_err_t err = nvs_flash_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "NVS init failed: %s", esp_err_to_name(err));
        set_error(ERR_FLASH);
        return;
    }
    ESP_ERROR_CHECK(nimble_port_init());
    ble_svc_gap_init();
    ble_svc_gatt_init();
    ESP_ERROR_CHECK(ble_svc_gap_device_name_set(DEVICE_NAME));
    ESP_ERROR_CHECK(ble_gatts_count_cfg(GATT_SERVICES));
    ESP_ERROR_CHECK(ble_gatts_add_svcs(GATT_SERVICES));
    ble_hs_cfg.sync_cb = on_sync;
    nimble_port_freertos_init(host_task);
}
