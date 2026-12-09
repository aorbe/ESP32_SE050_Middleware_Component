#include "esp_log.h"
#include "esp_heap_caps.h"

#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

/* NXP Plug & Trust headers */
#include "se05x_APDU.h"
#include "se05x_enums.h"
#include "smCom.h"
#include "sm_apdu.h"
#include "psa/crypto.h"
#include "se051.h"

#define SSS_AUTH_KEY_ENC \
    { 0x35, 0xC2, 0x56, 0x45, 0x89, 0x58, 0xA3, 0x4F, 0x61, 0x36, 0x15, 0x5F, 0x82, 0x09, 0xD6, 0xCD, }
#define SSS_AUTH_KEY_MAC \
    { 0xAF, 0x17, 0x7D, 0x5D, 0xBD, 0xF7, 0xC0, 0xD5, 0xC1, 0x0A, 0x05, 0xB9, 0xF1, 0x60, 0x7F, 0x78, }
#define SSS_AUTH_KEY_DEK \
    { 0xA1, 0xBC, 0x84, 0x38, 0xBF, 0x77, 0x93, 0x5B, 0x36, 0x1A, 0x44, 0x25, 0xFE, 0x79, 0xFA, 0x29, }

static const char *TAG = "NfcSe5x";

#define SCP03_MAX_AUTH_KEY_SIZE     32

static bool g_session_active = false;
static sss_session_t g_host_session;
static sss_key_store_t g_host_ks;
static sss_session_t g_session;

static SE_Connect_Ctx_t g_connect_ctx;
static NXSCP03_StaticCtx_t g_static_ctx;
static NXSCP03_DynCtx_t    g_dyn_ctx;

// Standard Auth Object ID range in IoT Applet
#define NFC_APPLET_SCP03_OBJ_ID   0x7DA00001 
#define NFC_APPLET_SCP03_VERSION  0x0B

/* =========================================================================
 * Keys: SE051C (OEF ID: 0xA8FA)
 * ========================================================================= */
uint8_t se051c_enc[16] = { 0xBF, 0xC2, 0xDB, 0xE1, 0x82, 0x8E, 0x03, 0x5D, 0x3E, 0x7F, 0xA3, 0x6B, 0x90, 0x2A, 0x05, 0xC6 };
uint8_t se051c_mac[16] = { 0xBE, 0xF8, 0x5B, 0xD7, 0xBA, 0x04, 0x97, 0xD6, 0x28, 0x78, 0x1C, 0xE4, 0x7B, 0x18, 0x8C, 0x96 };
uint8_t se051c_dek[16] = { 0xD8, 0x73, 0xF3, 0x16, 0xBE, 0x29, 0x7F, 0x2F, 0xC9, 0xC0, 0xE4, 0x5F, 0x54, 0x71, 0x06, 0x99 };


// Host context objects
static sss_key_store_t g_host_ks;


static sss_status_t alloc_and_set_host_key(sss_object_t *pKeyObj,
                                           uint32_t keyId,
                                           const uint8_t *pKeyData,
                                           size_t keyLen)
{
    sss_status_t status = sss_key_object_init(pKeyObj, &g_host_ks);
    if (status != kStatus_SSS_Success) return status;

    status = sss_key_object_allocate_handle(
        pKeyObj,
        keyId,
        kSSS_KeyPart_Default,
        kSSS_CipherType_AES,
        keyLen,
        kKeyObject_Mode_Transient
    );
    if (status != kStatus_SSS_Success) return status;

    return sss_key_store_set_key(&g_host_ks,
             pKeyObj, pKeyData, keyLen, keyLen * 8, NULL, 0);
}

/* Global Boot Context provided by Plug & Trust */

// /**
//  * @brief Pulse the SE051 ENA pin to hard-reset the chip before communication.
//  */
// static void se051_hardware_reset(void) {
//     gpio_config_t gpio_conf = {};                                                            
//     gpio_conf.intr_type = GPIO_INTR_DISABLE;                                             
//     gpio_conf.mode = GPIO_MODE_OUTPUT;                                                   
//     gpio_conf.pin_bit_mask = (1ULL << GPIO_SE_ENA);
//     gpio_conf.pull_down_en = GPIO_PULLDOWN_ENABLE;                                      
//     gpio_conf.pull_up_en = GPIO_PULLUP_DISABLE;                                           
//     ESP_ERROR_CHECK_WITHOUT_ABORT(gpio_config(&gpio_conf));  

//     /* ENA low to power off / reset */
//     gpio_set_level((gpio_num_t)GPIO_SE_ENA,0);
//     vTaskDelay(pdMS_TO_TICKS(10));

//     /* ENA high to wake up SE051 */
//     gpio_set_level((gpio_num_t)GPIO_SE_ENA,1);
//     vTaskDelay(pdMS_TO_TICKS(10)); // Give SE time to boot
// }


// Helper to register one static SCP03 key into host RAM keystore
static sss_status_t init_host_scp_key(sss_object_t *key_obj, uint32_t key_id,
     const uint8_t *key_bytes, size_t key_len)
{
    // Initialize the key object structure
    sss_status_t status = sss_key_object_init(key_obj, &g_host_ks);
    if (status != kStatus_SSS_Success) {
        return status;
    }

    // Check if the object ID already exists in the keystore
    status = sss_key_object_get_handle(key_obj, key_id);
    
    if (status != kStatus_SSS_Success) {
        // Object does NOT exist yet -> allocate a new handle
        status = sss_key_object_allocate_handle(
            key_obj,
            key_id,
            kSSS_KeyPart_Default,
            kSSS_CipherType_AES,
            key_len,
            kKeyObject_Mode_Transient
        );
        if (status != kStatus_SSS_Success) {
            ESP_LOGE(TAG, "sss_key_object_allocate_handle failed for id %lu: 0x%08X", key_id, status);
            return status;
        }
    } else {
        // Object already exists -> we reuse the existing handle!
    }

    // Set/update the key bytes into the keystore
    return sss_key_store_set_key(
        &g_host_ks,
        key_obj,
        key_bytes,
        key_len,
        key_len * 8,
        NULL,
        0
    );
}



/**
 * @brief Initializes I2C, authenticates SCP03, and extracts pSe05xSession_t.
 */
pSe05xSession_t se051_session_create() {


    sss_status_t status;
    // ESP_LOGI(TAG, "Resetting SE051 hardware via ENA pin...");
    // In future should be implemented to reduce consumption
    // se051_hardware_reset();

    if (!g_session_active) {

        // -------------------------------------------------------------
        // Open the HOST SOFTWARE session in ESP32 RAM
        // -------------------------------------------------------------
        status = sss_session_open(&g_host_session, kType_SSS_Software, 0, kSSS_ConnectionType_Plain, NULL);
        if (status != kStatus_SSS_Success) {
            ESP_LOGE(TAG, "Failed to open Host Software session: 0x%08X", status);
            return NULL;
        }

        status = sss_key_store_context_init(&g_host_ks, &g_host_session);
        if (status != kStatus_SSS_Success) return NULL;

        status = sss_key_store_allocate(&g_host_ks, 0);
        if (status != kStatus_SSS_Success) return NULL;

        // -------------------------------------------------------------
        // Store SCP03 keys in ESP32 RAM
        // -------------------------------------------------------------
        memset(&g_static_ctx, 0, sizeof(g_static_ctx));
        memset(&g_dyn_ctx, 0, sizeof(g_dyn_ctx));

        init_host_scp_key(&g_static_ctx.Enc, 1, se051c_enc, 16);
        init_host_scp_key(&g_static_ctx.Mac, 2, se051c_mac, 16);
        init_host_scp_key(&g_static_ctx.Dek, 3, se051c_dek, 16);
        init_host_scp_key(&g_dyn_ctx.Enc, 4,  se051c_enc, 16);
        init_host_scp_key(&g_dyn_ctx.Mac, 5,  se051c_mac, 16);
        init_host_scp_key(&g_dyn_ctx.Rmac, 6, se051c_dek, 16);


        g_static_ctx.keyVerNo = NFC_APPLET_SCP03_VERSION;
        g_static_ctx.key_len  = 16;

        // -------------------------------------------------------------
        // Setup connection context
        // -------------------------------------------------------------
        memset(&g_connect_ctx, 0, sizeof(g_connect_ctx));
        g_connect_ctx.connType                  = kType_SE_Conn_Type_T1oI2C;
        g_connect_ctx.portName                  = NULL;
        g_connect_ctx.auth.authType             = kSSS_AuthType_SCP03;
        g_connect_ctx.auth.ctx.scp03.pStatic_ctx = &g_static_ctx;
        g_connect_ctx.auth.ctx.scp03.pDyn_ctx    = &g_dyn_ctx;

        // Ensure I2C peripheral is ready
        axI2CInit(NULL, NULL);

        // -------------------------------------------------------------
        // Open the Encrypted Session
        // -------------------------------------------------------------
        ESP_LOGI(TAG, "Starting SCP03 handshake with SE051...");
        heap_caps_check_integrity_all(true);
        status = sss_session_open(
            &g_session,
            kType_SSS_SE_SE05x,
            0,                               // Application ID (0 for IoT Applet)
            kSSS_ConnectionType_Encrypted,   // <--- ENCRYPTED CONNECTION
            &g_connect_ctx                   // <--- Pointer to context
        );

        if (status != kStatus_SSS_Success) {
            ESP_LOGE(TAG, "Failed to establish SCP03 secure session: 0x%08X", status);
            return NULL;
        }

        ESP_LOGI(TAG, "Secure SCP03 Session successfully established!");

        g_session_active = true;
    }

    // Extract low-level session pointer for Se05x_API_* functions
    sss_se05x_session_t *p_se05x = (sss_se05x_session_t *)&g_session;
    return &p_se05x->s_ctx;
}

/**
 * @brief Closes SCP03 session, releases I2C bus and allocated memory.
 */
void se051_session_close(void) {
    ESP_LOGI(TAG, "Closing SE051 session...");
    
    // Erase the transient SCP03 keys if allocated
    // if (&g_static_ctx.Enc.keyStore != NULL) sss_key_object_free(&g_static_ctx.Enc);
    // if (&g_static_ctx.Mac.keyStore != NULL) sss_key_object_free(&g_static_ctx.Mac);
    // if (&g_static_ctx.Dek.keyStore != NULL) sss_key_object_free(&g_static_ctx.Dek);
    // if (&g_dyn_ctx.Enc.keyStore != NULL) sss_key_object_free(&g_dyn_ctx.Enc);
    // if (&g_dyn_ctx.Mac.keyStore != NULL) sss_key_object_free(&g_dyn_ctx.Mac);
    // if (&g_dyn_ctx.Rmac.keyStore != NULL) sss_key_object_free(&g_dyn_ctx.Rmac);

    // Free the keystore RAM
    if (g_host_ks.session != NULL) {
        sss_key_store_context_free(&g_host_ks);
    }

    if (!g_session_active) {
        return;
    }

    // Cleanly close the session
    sss_session_close(&g_session);
    memset(&g_session, 0, sizeof(g_session));

    g_session_active = false;
    
    // if (session_ctx != NULL && session_ctx->conn_context != NULL) {
    //     // Send session close APDU
    //     Se05x_API_SessionClose(session_ctx);

    //     // Close T=1oI2C transport layer
    //     smComT1oI2C_Close(session_ctx->conn_context);
    //     session_ctx->conn_context = NULL;
    // }
    // ex_sss_session_close(gex_sss_boot_ctx);
    
    // /* Turn off ENA */
    // gpio_set_level(GPIO_SE_ENA, 0);
}