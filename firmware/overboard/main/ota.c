#include "ota.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "mbedtls/base64.h"
#include "mbedtls/sha256.h"

#include "board.h"
#include "ui.h"

static const char *TAG = "ota";

#define OTA_CHUNK_MAX 720                      // Bytes je Stueck (Base64 und JSON passen so in eine Zeile von 1024 Bytes)
#define CONFIRM_TIMEOUT_US (90LL * 1000000LL)  // so lange wartet eine neue Firmware auf das PC-Programm, sonst Rueckfall

static void (*s_send)(const char *line);

static struct {
    bool active;
    esp_ota_handle_t handle;
    const esp_partition_t *part;
    size_t size, got;
    mbedtls_sha256_context sha;
    uint8_t want[32];
} s_ota;

static bool s_pending;                         // diese Firmware wartet auf Bestaetigung
static esp_timer_handle_t s_confirm_timer, s_restart_timer;

void ota_set_sender(void (*send_line)(const char *line)) { s_send = send_line; }

static void send_ack(void)
{
    char line[48];
    snprintf(line, sizeof(line), "{\"t\":\"ota_ack\",\"off\":%u}", (unsigned)s_ota.got);
    if (s_send) s_send(line);
}

static void send_result(bool ok, const char *error)
{
    char line[160];
    if (ok) snprintf(line, sizeof(line), "{\"t\":\"ota_result\",\"ok\":true}");
    else snprintf(line, sizeof(line), "{\"t\":\"ota_result\",\"ok\":false,\"error\":\"%.100s\"}", error ? error : "?");
    if (s_send) s_send(line);
    if (!ok) ui_restore_backlight();               // gescheitert: Anzeige wieder einschalten
}

static void abort_update(void)
{
    if (s_ota.active) {
        esp_ota_abort(s_ota.handle);
        mbedtls_sha256_free(&s_ota.sha);
    }
    s_ota.active = false;
}

static void restart_cb(void *arg)
{
    (void)arg;
    esp_restart();
}

static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool parse_sha(const char *hex, uint8_t *out)
{
    if (!hex || strlen(hex) != 64) return false;
    for (int i = 0; i < 32; i++) {
        int a = hex_nibble(hex[2 * i]), b = hex_nibble(hex[2 * i + 1]);
        if (a < 0 || b < 0) return false;
        out[i] = (uint8_t)(a * 16 + b);
    }
    return true;
}

static void do_begin(const cJSON *root)
{
    abort_update();
    const cJSON *size = cJSON_GetObjectItem(root, "size"), *sha = cJSON_GetObjectItem(root, "sha");
    if (!cJSON_IsNumber(size) || size->valuedouble < 100000 || !cJSON_IsString(sha) || !parse_sha(sha->valuestring, s_ota.want)) {
        send_result(false, "ungueltiger Beginn (size, sha)");
        return;
    }
    s_ota.part = esp_ota_get_next_update_partition(NULL);
    if (!s_ota.part) {
        send_result(false, "kein freier Programmplatz (Partitionstabelle ohne zwei Programmplaetze)");
        return;
    }
    s_ota.size = (size_t)size->valuedouble;
    if (s_ota.size > s_ota.part->size) {
        send_result(false, "Firmware ist groesser als der Programmplatz");
        return;
    }
    board_set_backlight(0);                                         // das Schreiben ins Flash laesst das Display flackern: waehrenddessen aus
    esp_err_t err = esp_ota_begin(s_ota.part, OTA_WITH_SEQUENTIAL_WRITES, &s_ota.handle);
    if (err != ESP_OK) {
        send_result(false, esp_err_to_name(err));
        return;
    }
    mbedtls_sha256_init(&s_ota.sha);
    mbedtls_sha256_starts(&s_ota.sha, 0);
    s_ota.got = 0;
    s_ota.active = true;
    ESP_LOGI(TAG, "Update beginnt: %u Bytes nach %s", (unsigned)s_ota.size, s_ota.part->label);
    send_ack();
}

static void do_data(const cJSON *root)
{
    const cJSON *off = cJSON_GetObjectItem(root, "off"), *d = cJSON_GetObjectItem(root, "d");
    if (!s_ota.active || !cJSON_IsNumber(off) || !cJSON_IsString(d) || (size_t)off->valuedouble != s_ota.got) {
        abort_update();
        send_result(false, "Stueck ausser der Reihe");
        return;
    }
    uint8_t buf[OTA_CHUNK_MAX + 8];
    size_t olen = 0;
    if (mbedtls_base64_decode(buf, sizeof(buf), &olen, (const unsigned char *)d->valuestring, strlen(d->valuestring)) != 0 ||
        olen == 0 || s_ota.got + olen > s_ota.size) {
        abort_update();
        send_result(false, "Stueck nicht lesbar oder zu viel");
        return;
    }
    esp_err_t err = esp_ota_write(s_ota.handle, buf, olen);
    if (err != ESP_OK) {
        abort_update();
        send_result(false, esp_err_to_name(err));
        return;
    }
    mbedtls_sha256_update(&s_ota.sha, buf, olen);
    s_ota.got += olen;
    send_ack();
}

static void do_end(void)
{
    if (!s_ota.active || s_ota.got != s_ota.size) {
        abort_update();
        send_result(false, "unvollstaendig");
        return;
    }
    uint8_t have[32];
    mbedtls_sha256_finish(&s_ota.sha, have);
    mbedtls_sha256_free(&s_ota.sha);
    if (memcmp(have, s_ota.want, sizeof(have)) != 0) {
        esp_ota_abort(s_ota.handle);
        s_ota.active = false;
        send_result(false, "Pruefsumme stimmt nicht");
        return;
    }
    esp_err_t err = esp_ota_end(s_ota.handle);                      // prueft das Abbild (Kopf, Pruefsumme)
    s_ota.active = false;
    if (err != ESP_OK) {
        send_result(false, err == ESP_ERR_OTA_VALIDATE_FAILED ? "Abbild ungueltig" : esp_err_to_name(err));
        return;
    }
    err = esp_ota_set_boot_partition(s_ota.part);
    if (err != ESP_OK) {
        send_result(false, esp_err_to_name(err));
        return;
    }
    ESP_LOGI(TAG, "Update fertig, Neustart nach %s", s_ota.part->label);
    send_result(true, NULL);
    if (!s_restart_timer) {
        const esp_timer_create_args_t args = { .callback = restart_cb, .name = "ota_restart" };
        esp_timer_create(&args, &s_restart_timer);
    }
    esp_timer_start_once(s_restart_timer, 800000);                  // dem PC Zeit fuer die Antwort geben
}

bool ota_handle(const char *type, const cJSON *root)
{
    if (strncmp(type, "ota_", 4) != 0) return false;
    if (!strcmp(type, "ota_begin")) do_begin(root);
    else if (!strcmp(type, "ota_data")) do_data(root);
    else if (!strcmp(type, "ota_end")) do_end();
    else if (!strcmp(type, "ota_abort")) {
        abort_update();
        ui_restore_backlight();
        ESP_LOGW(TAG, "Update abgebrochen");
    }
    return true;
}

static void confirm_timeout_cb(void *arg)
{
    (void)arg;
    ESP_LOGE(TAG, "Neue Firmware hat sich nicht beim PC-Programm gemeldet: Rueckfall auf die vorige");
    esp_ota_mark_app_invalid_rollback_and_reboot();
}

void ota_boot_check(void)
{
    const esp_partition_t *run = esp_ota_get_running_partition();
    esp_ota_img_states_t state;
    ESP_LOGI(TAG, "Laeuft aus %s", run ? run->label : "?");
    if (run && esp_ota_get_state_partition(run, &state) == ESP_OK && state == ESP_OTA_IMG_PENDING_VERIFY) {
        s_pending = true;
        const esp_timer_create_args_t args = { .callback = confirm_timeout_cb, .name = "ota_confirm" };
        if (esp_timer_create(&args, &s_confirm_timer) == ESP_OK) esp_timer_start_once(s_confirm_timer, CONFIRM_TIMEOUT_US);
        ESP_LOGW(TAG, "Neue Firmware wartet auf Bestaetigung durch das PC-Programm (90 s)");
    }
}

void ota_confirm(void)
{
    if (!s_pending) return;
    s_pending = false;
    if (s_confirm_timer) esp_timer_stop(s_confirm_timer);
    esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
    ESP_LOGI(TAG, "Neue Firmware bestaetigt (%s)", esp_err_to_name(err));
}

const char *ota_running_slot(void)
{
    const esp_partition_t *run = esp_ota_get_running_partition();
    return run ? run->label : "?";
}
