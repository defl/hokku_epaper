#pragma once
#include <stdint.h>

#define IMAGE_SEQ_NUM (2)
typedef uint8_t image_seq_t;

typedef enum { IMAGE_STATE_UNVERIFIED = 0, IMAGE_STATE_VERIFIED = 1, IMAGE_STATE_UNDEFINED = 2 } image_state_t;
typedef struct image_cfg { image_seq_t seq; image_state_t state; } image_cfg_t;
typedef enum { IMAGE_INVALID = 0, IMAGE_VALID = 1 } image_val_t;

typedef struct image_ota_param {
    uint32_t    ota_flash : 8;
    uint32_t    ota_size  : 24;
    uint32_t    ota_addr;
    uint16_t    img_max_size;
    uint16_t    img_xz_max_size;
    uint32_t    bl_size;
    image_seq_t running_seq;
    uint8_t     flash[IMAGE_SEQ_NUM];
    uint32_t    addr[IMAGE_SEQ_NUM];
} image_ota_param_t;

#define IMAGE_AREA_SIZE(size) ((size) * 1024)
#define IMAGE_INVALID_ADDR    (0xFFFFFFFF)
#define IMAGE_INVALID_SIZE    (0xFFFF)

/* Section headers, as in the SDK (image.h). */
#define IMAGE_MAGIC_NUMBER    (0x48495741)
#define IMAGE_BOOT_ID         (0xA5FF5A00)
#define IMAGE_APP_ID          (0xA5FE5A01)
#define IMAGE_APP_XIP_ID      (0xA5FD5A02)
#define IMAGE_ATTR_FLAG_COMPRESS (1 << 4)

typedef struct section_header {
    uint32_t magic_number;
    uint32_t version;
    uint16_t header_chksum;
    uint16_t data_chksum;
    uint32_t data_size;
    uint32_t load_addr;
    uint32_t entry;
    uint32_t body_len;
    uint32_t attribute;
    uint32_t next_addr;
    uint32_t id;
    uint32_t priv[6];
} section_header_t;

#define IMAGE_HEADER_SIZE     sizeof(section_header_t)

/* Mock header check: the real one verifies the magic and a 16-bit checksum of
 * the header; here a header is valid when the magic is right and
 * header_chksum is not 0xDEAD (the tests' way of corrupting one). */
static inline image_val_t image_check_header(section_header_t *sh)
{
    return (sh->magic_number == IMAGE_MAGIC_NUMBER && sh->header_chksum != 0xDEAD)
               ? IMAGE_VALID : IMAGE_INVALID;
}

/* ── Controllable mock state ──────────────────────────────────────────── */
static image_seq_t         _mock_image_running_seq;
static image_val_t         _mock_image_check_sections_result;
static int                 _mock_image_set_cfg_result;   /* 0 = success, -1 = failure */
static image_cfg_t         _mock_image_set_cfg_last;      /* what was last passed in */
static int                 _mock_image_set_cfg_call_count;
static const image_ota_param_t *_mock_image_ota_param;   /* NULL to test the !iop guard */
static int                 _mock_image_init_result;       /* 0 = success */
/* The boot cfg in flash: what image_get_cfg() decodes. A successful
 * image_set_cfg() stores into it unless _mock_image_set_cfg_lost (a write the
 * ROM reported good that the flash did not keep). */
static image_cfg_t         _mock_image_cfg;
static int                 _mock_image_set_cfg_lost;
static int                 _mock_image_set_cfg_error_after_write;
static int                 _mock_image_get_cfg_call_count;
static int                 _mock_image_get_cfg_result;    /* 0 = success */
static int                 _mock_image_get_cfg_fail_after_set; /* fail reads after Nth write */

static inline int image_init(uint32_t flash, uint32_t addr, uint32_t max_size)
{ (void)flash; (void)addr; (void)max_size; return _mock_image_init_result; }

static inline image_seq_t image_get_running_seq(void) { return _mock_image_running_seq; }

static inline image_val_t image_check_sections(image_seq_t seq)
{ (void)seq; return _mock_image_check_sections_result; }

static inline int image_set_cfg(image_cfg_t *cfg)
{
    _mock_image_set_cfg_last = *cfg;
    _mock_image_set_cfg_call_count++;
    if (_mock_image_set_cfg_result == 0 && !_mock_image_set_cfg_lost)
        _mock_image_cfg = *cfg;
    return _mock_image_set_cfg_error_after_write ? -1 : _mock_image_set_cfg_result;
}

static inline const image_ota_param_t *image_get_ota_param(void) { return _mock_image_ota_param; }

static inline int image_get_cfg(image_cfg_t *cfg)
{
    _mock_image_get_cfg_call_count++;
    if (_mock_image_get_cfg_result != 0 ||
        (_mock_image_get_cfg_fail_after_set &&
         _mock_image_set_cfg_call_count >= _mock_image_get_cfg_fail_after_set))
        return -1;
    *cfg = _mock_image_cfg;
    return 0;
}
