#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "driver/gpio.h"
#include "esp_sleep.h"
#include "driver/rtc_io.h"
#include "constants.h"
#include "mqtt_helper.h"
#include "sensor.h"

#define LED_GPIO 2  // Built-in LED on most ESP32 boards

// Deep sleep configuration
#define DEEP_SLEEP_DURATION_MINUTES 30
#define uS_TO_S_FACTOR 1000000ULL  // Conversion factor for micro seconds to seconds

static const char *TAG = _APP_NAME;

// WiFi credentials - Change these to your WiFi network
#define WIFI_SSID      "DayFi"
#define WIFI_PASS      "PumpkinBlue"

// FreeRTOS event group to signal when we are connected
static EventGroupHandle_t s_wifi_event_group;
#define WIFI_CONNECTED_BIT BIT0
#define WIFI_FAIL_BIT      BIT1

static int s_retry_num = 0;
#define EXAMPLE_ESP_MAXIMUM_RETRY 5

// WiFi event handler
static void event_handler(void* arg, esp_event_base_t event_base,
                                int32_t event_id, void* event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        if (s_retry_num < EXAMPLE_ESP_MAXIMUM_RETRY) {
            esp_wifi_connect();
            s_retry_num++;
            ESP_LOGI(TAG, "retry to connect to the AP");
        } else {
            xEventGroupSetBits(s_wifi_event_group, WIFI_FAIL_BIT);
        }
        ESP_LOGI(TAG,"connect to the AP fail");
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t* event = (ip_event_got_ip_t*) event_data;
        ESP_LOGI(TAG, "got ip:" IPSTR, IP2STR(&event->ip_info.ip));
        s_retry_num = 0;
        xEventGroupSetBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
    }
}

// WiFi initialization function
void wifi_init_sta(void)
{
    s_wifi_event_group = xEventGroupCreate();

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    esp_event_handler_instance_t instance_any_id;
    esp_event_handler_instance_t instance_got_ip;
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT,
                                                        ESP_EVENT_ANY_ID,
                                                        &event_handler,
                                                        NULL,
                                                        &instance_any_id));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT,
                                                        IP_EVENT_STA_GOT_IP,
                                                        &event_handler,
                                                        NULL,
                                                        &instance_got_ip));

    wifi_config_t wifi_config = {
        .sta = {
            .ssid = WIFI_SSID,
            .password = WIFI_PASS,
            .threshold.authmode = WIFI_AUTH_WPA2_PSK,
        },
    };
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA) );
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config) );
    ESP_ERROR_CHECK(esp_wifi_start() );

    ESP_LOGI(TAG, "wifi_init_sta finished.");

    /* Waiting until either the connection is established (WIFI_CONNECTED_BIT) or connection failed for the maximum
     * number of re-tries (WIFI_FAIL_BIT). The bits are set by event_handler() (see above) */
    EventBits_t bits = xEventGroupWaitBits(s_wifi_event_group,
            WIFI_CONNECTED_BIT | WIFI_FAIL_BIT,
            pdFALSE,
            pdFALSE,
            portMAX_DELAY);

    /* xEventGroupWaitBits() returns the bits before the call returned, hence we can test which event actually
     * happened. */
    if (bits & WIFI_CONNECTED_BIT) {
        ESP_LOGI(TAG, "connected to ap SSID:%s password:%s", WIFI_SSID, WIFI_PASS);
    } else if (bits & WIFI_FAIL_BIT) {
        ESP_LOGI(TAG, "Failed to connect to SSID:%s, password:%s", WIFI_SSID, WIFI_PASS);
    } else {
        ESP_LOGE(TAG, "UNEXPECTED EVENT");
    }
}


// Function to send a single MQTT message and then sleep
static void send_moisture_data_and_sleep(void)
{
    // Initialize WiFi
    wifi_init_sta();
    
    // Wait a bit for WiFi connection to stabilize
    vTaskDelay(5000 / portTICK_PERIOD_MS);

    // Read moisture sensor data
    int moisture_level = read_moisture_sensor();
    char mqtt_message[256];
    snprintf(mqtt_message, sizeof(mqtt_message),
        "{"
        "\"device\":\"ESP32_Moisture_Sensor\","
        "\"moisture_percentage\":%d,"
        "\"status\":\"%s\","
        "\"timestamp\":%lld,"
        "\"wake_reason\":\"%s\""
        "}",
        moisture_level,
        moisture_level > 70 ? "Wet" : moisture_level > 30 ? "Moist" : "Dry",
        esp_timer_get_time() / 1000000LL,
        esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_TIMER ? "Timer" : "Boot"
    );
    mqtt_send_data( mqtt_message );

    // Configure deep sleep
    ESP_LOGI(TAG, "Going to deep sleep for %d minutes", DEEP_SLEEP_DURATION_MINUTES);
    
    // Configure timer wakeup
    esp_sleep_enable_timer_wakeup(DEEP_SLEEP_DURATION_MINUTES * 60 * uS_TO_S_FACTOR);
    
    // Optional: Isolate GPIO pins to reduce power consumption
    // gpio_deep_sleep_hold_en();
    
    // Enter deep sleep
    esp_deep_sleep_start();
}

void app_main() {
    // Initialize NVS (required for WiFi)
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    // Print wake up reason
    esp_sleep_wakeup_cause_t wakeup_reason = esp_sleep_get_wakeup_cause();
    switch(wakeup_reason) {
        case ESP_SLEEP_WAKEUP_TIMER:
            ESP_LOGI(TAG, "Wake up from timer");
            break;
        case ESP_SLEEP_WAKEUP_UNDEFINED:
        default:
            ESP_LOGI(TAG, "Wake up from power on or reset");
            break;
    }

    ESP_LOGI(TAG, "Starting XD-20 Moisture Sensor Deep Sleep Mode...");
    
    // Set LED pin as output and turn on briefly to indicate wake up
    gpio_set_direction(LED_GPIO, GPIO_MODE_OUTPUT); 
    gpio_set_level(LED_GPIO, 1);
    vTaskDelay(100 / portTICK_PERIOD_MS); // Brief LED flash
    gpio_set_level(LED_GPIO, 0);
    
    // Send moisture data and go to sleep
    send_moisture_data_and_sleep();
}