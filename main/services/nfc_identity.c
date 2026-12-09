/**
 * nfc_identity.c - 护工卡白名单 + 绑定（NVS：namespace "nfcid"，keys "wl"/"bind"）
 */
#include "nfc_identity.h"

#include <string.h>
#include <time.h>

#include "board_config.h"
#include "esp_log.h"
#include "mbedtls/sha256.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "nfc_id";
#define NVS_NS   "nfcid"
#define KEY_WL   "wl"
#define KEY_BIND "bind"

static nfc_whitelist_t s_wl;
static nfc_binding_t s_bind;
static bool s_inited;

static void digest_to_hex(const uint8_t *in, size_t len, char *out)
{
    static const char *hex = "0123456789abcdef";
    for (size_t i = 0; i < len; i++) {
        out[i * 2] = hex[(in[i] >> 4) & 0x0F];
        out[i * 2 + 1] = hex[in[i] & 0x0F];
    }
    out[len * 2] = '\0';
}

static esp_err_t save_wl(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_blob(h, KEY_WL, &s_wl, sizeof(s_wl));
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

static esp_err_t save_bind(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_blob(h, KEY_BIND, &s_bind, sizeof(s_bind));
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

esp_err_t nfc_id_init(void)
{
    if (s_inited) {
        return ESP_OK;
    }
    memset(&s_wl, 0, sizeof(s_wl));
    memset(&s_bind, 0, sizeof(s_bind));

    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "NVS 打开失败: %s，使用空白名单", esp_err_to_name(err));
        s_inited = true;
        return ESP_OK;
    }
    size_t len = sizeof(s_wl);
    if (nvs_get_blob(h, KEY_WL, &s_wl, &len) != ESP_OK || len != sizeof(s_wl)) {
        memset(&s_wl, 0, sizeof(s_wl));
    }
    len = sizeof(s_bind);
    if (nvs_get_blob(h, KEY_BIND, &s_bind, &len) != ESP_OK || len != sizeof(s_bind)) {
        memset(&s_bind, 0, sizeof(s_bind));
    }
    nvs_close(h);

    if (s_wl.count > NFC_ID_MAX_CARDS) {
        s_wl.count = NFC_ID_MAX_CARDS;
    }
    s_inited = true;
    ESP_LOGI(TAG, "身份模块就绪: 白名单 %u 张，绑定=%s%s%s",
             (unsigned)s_wl.count,
             s_bind.bound ? "是" : "否",
             s_bind.bound ? " 老人=" : "",
             s_bind.bound ? s_bind.person_id : "");
    return ESP_OK;
}

void nfc_id_digest(const uint8_t *uid, uint8_t uid_len, uint8_t out[NFC_ID_DIGEST_LEN])
{
    uint8_t hash[32] = {0};
    mbedtls_sha256(uid, uid_len, hash, 0);
    memcpy(out, hash, NFC_ID_DIGEST_LEN);
}

void nfc_id_digest_hex(const uint8_t digest[NFC_ID_DIGEST_LEN], char out[17])
{
    digest_to_hex(digest, NFC_ID_DIGEST_LEN, out);
}

int nfc_id_whitelist_count(void)
{
    return s_wl.count;
}

const nfc_whitelist_t *nfc_id_whitelist(void)
{
    return &s_wl;
}

int nfc_id_whitelist_add(const uint8_t digest[NFC_ID_DIGEST_LEN], const char *worker_no)
{
    if (s_wl.count >= NFC_ID_MAX_CARDS) {
        ESP_LOGW(TAG, "白名单已满（%d 张）", NFC_ID_MAX_CARDS);
        return -1;
    }
    for (int i = 0; i < s_wl.count; i++) {
        if (memcmp(s_wl.cards[i].digest, digest, NFC_ID_DIGEST_LEN) == 0) {
            return 0;   /* 已存在 */
        }
    }
    nfc_card_t *c = &s_wl.cards[s_wl.count];
    memcpy(c->digest, digest, NFC_ID_DIGEST_LEN);
    strncpy(c->worker_no, worker_no ? worker_no : "", NFC_ID_WORKER_LEN - 1);
    s_wl.count++;
    esp_err_t err = save_wl();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "保存白名单失败: %s", esp_err_to_name(err));
        return (int)err;
    }
    char hex[17];
    nfc_id_digest_hex(digest, hex);
    ESP_LOGI(TAG, "白名单新增: 摘要=%s 工号=%s（当前 %u 张）", hex, c->worker_no, (unsigned)s_wl.count);
    return 0;
}

bool nfc_id_whitelist_find(const uint8_t digest[NFC_ID_DIGEST_LEN], char *worker_out, size_t worker_len)
{
    for (int i = 0; i < s_wl.count; i++) {
        if (memcmp(s_wl.cards[i].digest, digest, NFC_ID_DIGEST_LEN) == 0) {
            if (worker_out && worker_len > 0) {
                strncpy(worker_out, s_wl.cards[i].worker_no, worker_len - 1);
                worker_out[worker_len - 1] = '\0';
            }
            return true;
        }
    }
    return false;
}

bool nfc_id_is_bound(void)
{
    return s_bind.bound;
}

const nfc_binding_t *nfc_id_binding(void)
{
    return &s_bind;
}

esp_err_t nfc_id_bind(const uint8_t digest[NFC_ID_DIGEST_LEN], const char *person_id, const char *worker_no)
{
    memset(&s_bind, 0, sizeof(s_bind));
    s_bind.bound = true;
    memcpy(s_bind.card_digest, digest, NFC_ID_DIGEST_LEN);
    strncpy(s_bind.person_id, person_id ? person_id : "local", NFC_ID_PERSON_LEN - 1);
    strncpy(s_bind.worker_no, worker_no ? worker_no : "", NFC_ID_WORKER_LEN - 1);
    s_bind.bind_ts = (uint32_t)time(NULL);
    esp_err_t err = save_bind();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "保存绑定失败: %s", esp_err_to_name(err));
        return err;
    }
    char hex[17];
    nfc_id_digest_hex(digest, hex);
    ESP_LOGI(TAG, "绑定成功: 卡摘要=%s 老人=%s 工号=%s", hex, s_bind.person_id, s_bind.worker_no);
    return ESP_OK;
}

esp_err_t nfc_id_unbind(void)
{
    memset(&s_bind, 0, sizeof(s_bind));
    esp_err_t err = save_bind();
    ESP_LOGI(TAG, "已解除绑定（白名单保留 %u 张）", (unsigned)s_wl.count);
    return err;
}

esp_err_t nfc_id_clear_all(void)
{
    memset(&s_wl, 0, sizeof(s_wl));
    memset(&s_bind, 0, sizeof(s_bind));
    esp_err_t err1 = save_wl();
    esp_err_t err2 = save_bind();
    ESP_LOGW(TAG, "已恢复出厂：白名单与绑定全部清空");
    return (err1 != ESP_OK) ? err1 : err2;
}
