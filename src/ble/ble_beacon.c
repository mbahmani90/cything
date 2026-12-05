/*
 * Station-mode scan beacon — NimBLE broadcaster, no GATT. See ble_beacon.h
 * and doc/ble-scan-beacon.md. Shares the controller / host bring-up with
 * the pairing service through ble_host.c; the two modes never coexist.
 *
 * Two flags gate advertising: the host must have synced (sync_cb, host
 * task) and the station must hold an IP (ble_beacon_on_ip, esp event loop
 * task). Whichever arrives second starts the advertiser; a mutex keeps the
 * stop/start pair atomic across the two tasks.
 *
 * With a GATT table (ble_app_gatt.c, doc/ble-gatt-server.md) the same
 * advertisement turns connectable (ADV_IND) and runs without an IP too —
 * the channel's services work with the router down; the manufacturer data
 * (the IP) is then simply left out. Once every connection slot is taken it
 * falls back to non-connectable so the scan beacon keeps going.
 */
#include "ble_beacon.h"

#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "ble/ble_nimble.h"
#include "ble/ble_config.h"
#include "ble/ble_host.h"
#include "ble/ble_app_gatt.h"
#include "ble/discovery_mode.h"
#include "aws/provisioning.h"
#include "common/cy_log.h"
#include "device_config/cy_config.h"
#include "wifi/wifi_info_handler.h"

/* One AD structure holds at most 29 bytes of data (31 - length - type). */
#define BEACON_NAME_MAX 29

/* Manufacturer Specific Data: company id LE, payload version, IPv4. */
#define MFG_LEN (2 + 1 + 4)

/* Filled in ble_beacon_start(): the base UUID is the channel's now. */
static ble_uuid128_t scan_svc_uuid;

static SemaphoreHandle_t lock;
static uint8_t  own_addr_type;
static bool     host_ready = false;
static bool     have_ip = false;
static bool     advertising = false;
static bool     gatt = false;           /* a GATT table is registered: connectable */
static uint8_t  mfg_data[MFG_LEN] = {
    (uint8_t)(BLE_BEACON_COMPANY_ID & 0xFF), (uint8_t)(BLE_BEACON_COMPANY_ID >> 8),
    BLE_BEACON_PAYLOAD_VER, 0, 0, 0, 0
};
/* Scan response with the ID as service data: 31 - (2 + 2 + 12) - 2 bytes of name. */
#define BEACON_NAME_WITH_ID_MAX (31 - (2 + 2 + BLE_BEACON_ID_LEN) - 2)

static char     adv_name[BEACON_NAME_MAX + 1];
static bool     adv_name_complete = true;
/* Service data: UUID (LE) | the deviceId's 12 bytes. Valid when has_id_data. */
static uint8_t  id_svc_data[2 + BLE_BEACON_ID_LEN];
static bool     has_id_data = false;
/* The deviceId: GAP name (bonding prompt, connected clients) and logs. */
static char     gap_name[BEACON_NAME_MAX + 1];

static int b64url_value(char c){
    if(c >= 'A' && c <= 'Z') return c - 'A';
    if(c >= 'a' && c <= 'z') return c - 'a' + 26;
    if(c >= '0' && c <= '9') return c - '0' + 52;
    if(c == '-') return 62;
    if(c == '_') return 63;
    return -1;
}

/* "dev_" + 16 base64url characters -> the 12 bytes the backend drew
 * (provision-device: 'dev_' + randomBytes(12).toString('base64url')).
 * False for any other form; the beacon then keeps the old text name. */
static bool decode_device_id(const char *device_id, uint8_t out[BLE_BEACON_ID_LEN]){
    if(strncmp(device_id, "dev_", 4) != 0 || strlen(device_id) != 4 + 16){
        return false;
    }
    const char *s = device_id + 4;
    for(int group = 0; group < 4; group++){
        uint32_t v = 0;
        for(int i = 0; i < 4; i++){
            int d = b64url_value(s[group * 4 + i]);
            if(d < 0){
                return false;
            }
            v = (v << 6) | (uint32_t)d;
        }
        out[group * 3]     = (uint8_t)(v >> 16);
        out[group * 3 + 1] = (uint8_t)(v >> 8);
        out[group * 3 + 2] = (uint8_t)v;
    }
    return true;
}

/* Copies at most max bytes of src without splitting a UTF-8 character.
 * Returns true when all of src fit. */
static bool copy_utf8(char *dst, size_t max, const char *src){
    size_t len = strlen(src);
    if(len <= max){
        memcpy(dst, src, len);
        dst[len] = '\0';
        return true;
    }
    size_t cut = max;
    while(cut > 0 && ((uint8_t)src[cut] & 0xC0) == 0x80){
        cut--;                              /* src[cut] continues a character: cut before it */
    }
    memcpy(dst, src, cut);
    dst[cut] = '\0';
    return false;
}

/* Identity for the scan response. Provisioned: the deviceId as 12 bytes of
 * service data and the device name as the local name (falls back to the
 * deviceId as the name when the ID isn't in the backend's form or the name
 * is empty). Not provisioned: the unit suffix the soft-AP / pairing name also
 * carry. Fixed for this boot — a provisioning handshake ends in a reboot
 * (aws/provisioning.c PFIN). */
static void build_name(void){
    char source_terminal_id[PROV_SOURCE_TERMINAL_ID_MAX];
    char device_id[PROV_DEVICE_ID_MAX];
    char provision_state[16];
    provisioning_get_scan_fields(source_terminal_id, sizeof(source_terminal_id),
                                 device_id, sizeof(device_id),
                                 provision_state, sizeof(provision_state));
    has_id_data = false;
    if(device_id[0] != '\0'){
        snprintf(gap_name, sizeof(gap_name), "%.*s", BEACON_NAME_MAX, device_id);
        if(cy_device_name[0] != '\0' && decode_device_id(device_id, id_svc_data + 2)){
            id_svc_data[0] = (uint8_t)(BLE_BEACON_ID_SVC16 & 0xFF);
            id_svc_data[1] = (uint8_t)(BLE_BEACON_ID_SVC16 >> 8);
            has_id_data = true;
            adv_name_complete = copy_utf8(adv_name, BEACON_NAME_WITH_ID_MAX, cy_device_name);
        }else{
            adv_name_complete = strlen(device_id) <= BEACON_NAME_MAX;
            snprintf(adv_name, sizeof(adv_name), "%.*s", BEACON_NAME_MAX, device_id);
        }
    }else{
        char suffix[7];
        wifi_get_unit_suffix(suffix, sizeof(suffix));
        snprintf(adv_name, sizeof(adv_name), "%s%s", BLE_PAIRING_NAME_PREFIX, suffix);
        adv_name_complete = true;
        snprintf(gap_name, sizeof(gap_name), "%s", adv_name);
    }
}

static int gap_event(struct ble_gap_event *event, void *arg);

/* Caller holds `lock`. */
static void stop_advertising_locked(void){
    if(!advertising){
        return;
    }
    int rc = ble_gap_adv_stop();
    if(rc != 0 && rc != BLE_HS_EALREADY){
        CY_LOGW(BLE_DB, "beacon stop failed, rc=%d", rc);
    }
    advertising = false;
}

/* Caller holds `lock`. Restarts if already running so a new IP takes
 * effect — advertising data cannot be changed while the set is active. */
static void start_advertising_locked(void){
    struct ble_gap_adv_params adv_params;
    struct ble_hs_adv_fields fields;
    struct ble_hs_adv_fields rsp_fields;
    int rc;

    if(!host_ready || (!have_ip && !gatt)){
        return;
    }

    if(!discovery_mode_should_advertise_ble()){
        CY_LOGI(BLE_DB, "beacon off: discovery mode is Wi-Fi only");
        stop_advertising_locked();
        return;
    }

    stop_advertising_locked();

    /* Advertising packet: 3 (flags) + 18 (UUID) + 9 (mfg) = 30 of 31 bytes.
     * The UUID must sit here, not in the scan response: iOS and Android's
     * hardware filters only look at the advertising packet. No IP (GATT
     * server with the router down): no manufacturer data at all, so a phone
     * never tries a stale or zero address. */
    memset(&fields, 0, sizeof(fields));
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    fields.uuids128 = (ble_uuid128_t *)&scan_svc_uuid;
    fields.num_uuids128 = 1;
    fields.uuids128_is_complete = 1;
    if(have_ip){
        fields.mfg_data = mfg_data;
        fields.mfg_data_len = sizeof(mfg_data);
    }
    rc = ble_gap_adv_set_fields(&fields);
    if(rc != 0){
        CY_LOGE(BLE_DB, "beacon adv fields failed, rc=%d", rc);
        return;
    }

    /* Scan response: the deviceId's 12 bytes as service data (16 B) and the
     * device name as the local name (up to 13 B) — or, without the ID data,
     * the identity as the local name (up to 29 B). */
    memset(&rsp_fields, 0, sizeof(rsp_fields));
    if(has_id_data){
        rsp_fields.svc_data_uuid16 = id_svc_data;
        rsp_fields.svc_data_uuid16_len = sizeof(id_svc_data);
    }
    rsp_fields.name = (uint8_t *)adv_name;
    rsp_fields.name_len = strlen(adv_name);
    rsp_fields.name_is_complete = adv_name_complete;
    rc = ble_gap_adv_rsp_set_fields(&rsp_fields);
    if(rc != 0){
        CY_LOGE(BLE_DB, "beacon scan response failed, rc=%d", rc);
        return;
    }

    /* Non-connectable + scannable (ADV_SCAN_IND): nothing to connect to,
     * but an active scanner still gets the name. With a GATT table and a
     * free connection slot: connectable undirected (ADV_IND), which is
     * scannable too, so the payload a phone sees is the same. */
    bool connectable = gatt && ble_app_gatt_conn_slot_free();
    memset(&adv_params, 0, sizeof(adv_params));
    adv_params.conn_mode = connectable ? BLE_GAP_CONN_MODE_UND : BLE_GAP_CONN_MODE_NON;
    adv_params.disc_mode = BLE_GAP_DISC_MODE_GEN;
    adv_params.itvl_min  = BLE_GAP_ADV_ITVL_MS(BLE_BEACON_ADV_INTERVAL_MIN_MS);
    adv_params.itvl_max  = BLE_GAP_ADV_ITVL_MS(BLE_BEACON_ADV_INTERVAL_MAX_MS);
    rc = ble_gap_adv_start(own_addr_type, NULL, BLE_HS_FOREVER, &adv_params, gap_event, NULL);
    if(rc != 0){
        CY_LOGE(BLE_DB, "beacon start failed, rc=%d", rc);
        return;
    }
    advertising = true;
    if(have_ip){
        CY_LOGI(BLE_DB, "beacon advertising as %s at %u.%u.%u.%u%s", adv_name,
                mfg_data[3], mfg_data[4], mfg_data[5], mfg_data[6], connectable ? ", connectable" : "");
    }else{
        CY_LOGI(BLE_DB, "beacon advertising as %s, no IP%s", adv_name, connectable ? ", connectable" : "");
    }
}

static int gap_event(struct ble_gap_event *event, void *arg){
    /* The GATT server's share first: connection table, subscriptions,
     * pairing. Never takes `lock`, so a notification's NOTIFY_TX (fired on
     * the notifying task) cannot deadlock here. */
    int rc = ble_app_gatt_gap_event(event);

    switch(event->type){
    case BLE_GAP_EVENT_CONNECT:
    case BLE_GAP_EVENT_DISCONNECT:
        /* Connectable advertising ends on a connection (or a failed
         * attempt); a disconnect frees a slot. Either way re-advertise,
         * connectable while a slot is free. */
        xSemaphoreTake(lock, portMAX_DELAY);
        if(event->type == BLE_GAP_EVENT_CONNECT){
            advertising = false;
        }
        start_advertising_locked();
        xSemaphoreGive(lock);
        break;
    case BLE_GAP_EVENT_ADV_COMPLETE:
        /* Not expected with BLE_HS_FOREVER; resume if the controller ever
         * ends the set on its own. */
        xSemaphoreTake(lock, portMAX_DELAY);
        advertising = false;
        start_advertising_locked();
        xSemaphoreGive(lock);
        break;
    default:
        break;
    }
    return rc;
}

/* ---------------------------------------------------------------- host --- */

static void on_reset(int reason){
    CY_LOGE(BLE_DB, "host reset, reason %d", reason);
    xSemaphoreTake(lock, portMAX_DELAY);
    host_ready = false;
    advertising = false;
    xSemaphoreGive(lock);
}

static void on_sync(void){
    if(ble_host_resolve_addr(&own_addr_type) != 0){
        return;
    }
    xSemaphoreTake(lock, portMAX_DELAY);
    host_ready = true;
    start_advertising_locked();
    xSemaphoreGive(lock);
}

void ble_beacon_start(void){
    if(lock == NULL){
        lock = xSemaphoreCreateMutex();
    }
    ble_uuid128_from_base(&scan_svc_uuid, BLE_SCAN_SVC_ID);
    if(ble_host_init() != 0){
        return;
    }

    ble_hs_cfg.reset_cb = on_reset;
    ble_hs_cfg.sync_cb  = on_sync;
    ble_hs_cfg.store_status_cb = ble_store_util_status_rr;

    /* The host wants the GAP/GATT services registered even though nobody
     * can connect; the GAP name is what a generic scanner app shows. */
    ble_svc_gap_init();
    ble_svc_gatt_init();
    /* The channel's own services, if the sketch has a table. Before
     * ble_host_run(): the host builds the attribute table on sync. */
    gatt = ble_app_gatt_service_count() > 0 && ble_app_gatt_register() == 0;
    build_name();
    /* The GAP name stays the deviceId: it is what the bonding prompt and a
     * connected client see, and what the app's links match today. */
    ble_svc_gap_device_name_set(gap_name);

    ble_host_run();                         /* advertising starts from on_sync */
    ble_host_log_started(gatt ? "beacon + GATT server" : "beacon", gap_name);
}

void ble_beacon_on_ip(const esp_ip4_addr_t *ip){
    if(lock == NULL){
        return;                             /* ble_beacon_start() not called (or failed early) */
    }
    xSemaphoreTake(lock, portMAX_DELAY);
    mfg_data[3] = esp_ip4_addr1(ip);
    mfg_data[4] = esp_ip4_addr2(ip);
    mfg_data[5] = esp_ip4_addr3(ip);
    mfg_data[6] = esp_ip4_addr4(ip);
    have_ip = true;
    start_advertising_locked();
    xSemaphoreGive(lock);
}

void ble_beacon_on_ip_lost(void){
    if(lock == NULL){
        return;
    }
    xSemaphoreTake(lock, portMAX_DELAY);
    have_ip = false;
    stop_advertising_locked();
    start_advertising_locked();             /* GATT server: again, without the IP */
    xSemaphoreGive(lock);
}

void ble_beacon_apply_discovery_mode(void){
    if(lock == NULL){
        return;
    }
    xSemaphoreTake(lock, portMAX_DELAY);
    start_advertising_locked();             /* stops itself when the mode excludes BLE */
    xSemaphoreGive(lock);
}
