#include "http_ota_handler.h"

#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_https_ota.h"
#include "esp_system.h"

#include "device_config/device_config.h"
#include "aws/aws_iot_handler.h"
#include "aws/root_cert_auth.h"
#include "common/reset_handler.h"
#include "tcp_server/tcp_client_list.h"
#include "tcp_server/tcp_command.h"

/* Longest wait for the MQTT connection to close; it can be in the middle of
 * a TLS handshake or waiting for an ack. */
#define OTA_MQTT_PAUSE_TIMEOUT_MS  15000

/* HTTP receive buffer, also the size of each piece written to flash. */
#define OTA_HTTP_RX_BUFFER_SIZE    2048

/* The image is fetched in ranges of this size. TLS needs one free block as
 * big as the record it receives, and S3 fills records up to 16 KB whatever
 * size the client asks for; a short range keeps them short. The ranges share
 * one connection for as long as the server keeps it open. */
#define OTA_HTTP_RANGE_SIZE        8192

/* The request line holds the whole path and query of the URL; this is the
 * room for the rest of it and the headers. */
#define OTA_HTTP_TX_BUFFER_EXTRA   512

char firmwareUrl[4096] = "";

static void log_heap(const char *when){
    ESP_LOGI(TAG, "OTA heap %s: %u bytes free, largest block %u", when,
             (unsigned)esp_get_free_heap_size(),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
}

/* Downloads firmwareUrl into the next OTA partition and selects it for the
 * next boot, reporting progress to `sock`. */
static esp_err_t download_firmware(int sock){

    esp_http_client_config_t http_config = {
        .url = firmwareUrl,
        .cert_pem = root_cert_auth_pem,
        .buffer_size = OTA_HTTP_RX_BUFFER_SIZE,
        .buffer_size_tx = strlen(firmwareUrl) + OTA_HTTP_TX_BUFFER_EXTRA,
    };

    esp_https_ota_config_t ota_config = {
        .http_config = &http_config,
#if CONFIG_ESP_HTTPS_OTA_ENABLE_PARTIAL_DOWNLOAD    /* selected in Kconfig.projbuild */
        .partial_http_download = true,
        .max_http_request_size = OTA_HTTP_RANGE_SIZE,
#endif
    };

    esp_https_ota_handle_t https_ota_handle = NULL;
    esp_err_t ret = esp_https_ota_begin(&ota_config, &https_ota_handle);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "OTA Begin failed: %s", esp_err_to_name(ret));
        return ret;
    }

    // Get total size (Content-Length from HTTP headers)
    int total_size = esp_https_ota_get_image_size(https_ota_handle);
    ESP_LOGI(TAG, "Firmware size: %d bytes", total_size);

    int last_percent = -1;
    while (1) {
        ret = esp_https_ota_perform(https_ota_handle);
        if (ret != ESP_ERR_HTTPS_OTA_IN_PROGRESS) {
            break;
        }

        // Get how much has been read
        int bytes_read = esp_https_ota_get_image_len_read(https_ota_handle);

        if (total_size > 0) {
            int percent = (bytes_read * 100) / total_size;
            if (percent != last_percent) {
                ESP_LOGI(TAG, "Downloaded %d%%", percent);
                char progress[32];
                snprintf(progress, sizeof(progress), "%s%d", updateFirmwareSteps[UPDATE_FW_UPDATING].response, percent);
                send_raw_to_client(sock, progress);
                last_percent = percent;
            }
        } else {
            ESP_LOGI(TAG, "Downloaded %d bytes", bytes_read);
        }
    }

    if (ret != ESP_OK || !esp_https_ota_is_complete_data_received(https_ota_handle)) {
        ESP_LOGE(TAG, "OTA download failed: %s", esp_err_to_name(ret));
        esp_https_ota_abort(https_ota_handle);
        return ret != ESP_OK ? ret : ESP_FAIL;
    }

    // Checks the image; frees the handle whatever the result.
    ret = esp_https_ota_finish(https_ota_handle);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "OTA image refused: %s", esp_err_to_name(ret));
    }
    return ret;
}

void ota_task(void *pvParameter){

    ESP_LOGI(TAG, "Starting OTA update...");

    int sock = (int)(intptr_t)pvParameter;

    /* An ESP32 doesn't have the RAM for a second TLS session next to the
     * MQTT one, Wi-Fi and BLE. */
    log_heap("before closing MQTT");
    if (!aws_iot_pause(OTA_MQTT_PAUSE_TIMEOUT_MS)) {
        ESP_LOGW(TAG, "OTA: MQTT is still connected, trying anyway");
    }
    log_heap("before the download");

    if (download_firmware(sock) == ESP_OK) {
        ESP_LOGI(TAG, "OTA Success, restarting...");
        send_raw_to_client(sock, updateFirmwareSteps[UPDATE_FW_UPDATED].response);
        reboot_after_ms(2000);
    } else {
        send_raw_to_client(sock, UPDATE_FW_FAILED_RESPONSE);
        aws_iot_resume();
    }

    // A FreeRTOS task must not return: that aborts the device.
    vTaskDelete(NULL);
}
