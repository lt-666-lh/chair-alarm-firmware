/**
 * nfc_identity.h - 护工卡白名单 + 设备绑定（NVS 持久化，不存明文卡号）
 *
 * 设计（需求 v0.5 FR-01）:
 *  - 白名单：最多 BOARD_NFC_WHITELIST_MAX 张卡，每张存 SHA-256(UID) 前 8 字节摘要 + 工号
 *  - 绑定：设备 ↔ 老人/座位（一台设备可对多个，P0 先存一条绑定记录）
 *  - 长按 KEY1 3 s 进绑定模式后刷卡：加入白名单 + 绑定；长按 10 s：清空
 */
#ifndef NFC_IDENTITY_H
#define NFC_IDENTITY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#define NFC_ID_MAX_CARDS 8
#define NFC_ID_DIGEST_LEN 8
#define NFC_ID_WORKER_LEN 16
#define NFC_ID_PERSON_LEN 24

typedef struct {
    uint8_t digest[NFC_ID_DIGEST_LEN];
    char worker_no[NFC_ID_WORKER_LEN];
} nfc_card_t;

typedef struct {
    uint8_t count;
    nfc_card_t cards[NFC_ID_MAX_CARDS];
} nfc_whitelist_t;

typedef struct {
    bool bound;
    uint8_t card_digest[NFC_ID_DIGEST_LEN];
    char person_id[NFC_ID_PERSON_LEN];
    char worker_no[NFC_ID_WORKER_LEN];
    uint32_t bind_ts;
} nfc_binding_t;

esp_err_t nfc_id_init(void);

/* UID -> SHA-256 前 8 字节摘要 */
void nfc_id_digest(const uint8_t *uid, uint8_t uid_len, uint8_t out[NFC_ID_DIGEST_LEN]);
void nfc_id_digest_hex(const uint8_t digest[NFC_ID_DIGEST_LEN], char out[17]);

/* 白名单 */
int nfc_id_whitelist_count(void);
const nfc_whitelist_t *nfc_id_whitelist(void);
/* 返回 0=已存在/新增成功；非 0=NVS 错误；-1 白名单已满 */
int nfc_id_whitelist_add(const uint8_t digest[NFC_ID_DIGEST_LEN], const char *worker_no);
bool nfc_id_whitelist_find(const uint8_t digest[NFC_ID_DIGEST_LEN], char *worker_out, size_t worker_len);

/* 绑定 */
bool nfc_id_is_bound(void);
const nfc_binding_t *nfc_id_binding(void);
esp_err_t nfc_id_bind(const uint8_t digest[NFC_ID_DIGEST_LEN], const char *person_id, const char *worker_no);
esp_err_t nfc_id_unbind(void);
esp_err_t nfc_id_clear_all(void);

#endif /* NFC_IDENTITY_H */
