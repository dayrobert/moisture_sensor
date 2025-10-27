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
#include "esp_http_server.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_timer.h"
#include "driver/gpio.h"
#include "mqtt_client.h"
#include "esp_sleep.h"
#include "driver/rtc_io.h"

#define LED_GPIO 2  // Built-in LED on most ESP32 boards

// Deep sleep configuration
#define DEEP_SLEEP_DURATION_MINUTES 30
#define uS_TO_S_FACTOR 1000000ULL  // Conversion factor for micro seconds to seconds

static const char *TAG = "MOISTURE_SERVER";

// ADC Configuration for XD-20 Moisture Sensor
#define ADC_UNIT            ADC_UNIT_1
#define ADC_CHANNEL         ADC_CHANNEL_0  // GPIO36 (VP) - Change if using different pin
#define ADC_ATTEN           ADC_ATTEN_DB_12  // 0-3.3V range
#define ADC_WIDTH           ADC_BITWIDTH_12  // 12-bit resolution (0-4095)

// Moisture sensor calibration values (adjust based on your sensor)
#define MOISTURE_WET_VALUE   1200  // ADC reading when sensor is in water
#define MOISTURE_DRY_VALUE   3000  // ADC reading when sensor is in dry air

static adc_oneshot_unit_handle_t adc1_handle;
static adc_cali_handle_t adc1_cali_handle = NULL;

// MQTT client handle
static esp_mqtt_client_handle_t mqtt_client = NULL;

// WiFi credentials - Change these to your WiFi network
#define WIFI_SSID      "DayFi"
#define WIFI_PASS      "PumpkinBlue"

// MQTT Configuration
#define MQTT_BROKER_URI "mqtt://192.168.6.115:1883"  // Change to your MQTT broker
#define MQTT_TOPIC      "moisture/sensor/data"
#define MQTT_CLIENT_ID  "esp32_moisture_sensor"

// FreeRTOS event group to signal when we are connected
static EventGroupHandle_t s_wifi_event_group;
#define WIFI_CONNECTED_BIT BIT0
#define WIFI_FAIL_BIT      BIT1

static int s_retry_num = 0;
#define EXAMPLE_ESP_MAXIMUM_RETRY 5

// Function to initialize ADC for moisture sensor
static bool adc_calibration_init(adc_unit_t unit, adc_atten_t atten, adc_cali_handle_t *out_handle)
{
    adc_cali_handle_t handle = NULL;
    esp_err_t ret = ESP_FAIL;
    bool calibrated = false;

    if (!calibrated) {
        ESP_LOGI(TAG, "calibration scheme version is %s", "Line Fitting");
        adc_cali_line_fitting_config_t cali_config = {
            .unit_id = unit,
            .atten = atten,
            .bitwidth = ADC_WIDTH,
        };
        ret = adc_cali_create_scheme_line_fitting(&cali_config, &handle);
        if (ret == ESP_OK) {
            calibrated = true;
        }
    }

    *out_handle = handle;
    if (ret == ESP_OK) {
        ESP_LOGI(TAG, "Calibration Success");
    } else if (ret == ESP_ERR_NOT_SUPPORTED || !calibrated) {
        ESP_LOGW(TAG, "eFuse not burnt, skip software calibration");
    } else {
        ESP_LOGE(TAG, "Invalid arg or no memory");
    }

    return calibrated;
}

// Function to read moisture sensor value
static int read_moisture_sensor(void)
{
    int adc_raw;
    int voltage;
    
    // Read raw ADC value
    ESP_ERROR_CHECK(adc_oneshot_read(adc1_handle, ADC_CHANNEL, &adc_raw));
    
    // Convert to voltage if calibration is available
    if (adc1_cali_handle) {
        ESP_ERROR_CHECK(adc_cali_raw_to_voltage(adc1_cali_handle, adc_raw, &voltage));
    } else {
        // Fallback calculation if no calibration
        voltage = (adc_raw * 3300) / 4095; // Convert to mV
    }
    
    // Convert to moisture percentage (0-100%)
    // Higher ADC value = drier soil = lower moisture percentage
    int moisture_percent;
    if (adc_raw <= MOISTURE_WET_VALUE) {
        moisture_percent = 100; // Completely wet
    } else if (adc_raw >= MOISTURE_DRY_VALUE) {
        moisture_percent = 0;   // Completely dry
    } else {
        // Linear interpolation between wet and dry values
        moisture_percent = 100 - ((adc_raw - MOISTURE_WET_VALUE) * 100) / (MOISTURE_DRY_VALUE - MOISTURE_WET_VALUE);
    }
    
    ESP_LOGI(TAG, "ADC Raw: %d, Voltage: %d mV, Moisture: %d%%", adc_raw, voltage, moisture_percent);
    
    return moisture_percent;
}

// HTTP GET handler for root path - returns moisture data
static esp_err_t moisture_get_handler(httpd_req_t *req)
{
    char response_buffer[512];
    int moisture_level = read_moisture_sensor();
    
    // Create JSON response with moisture data
    snprintf(response_buffer, sizeof(response_buffer),
        "{\n"
        "  \"device\": \"ESP32 Moisture Monitor\",\n"
        "  \"sensor\": \"XD-20\",\n"
        "  \"moisture_percentage\": %d,\n"
        "  \"status\": \"%s\",\n"
        "  \"timestamp\": %lld\n"
        "}",
        moisture_level,
        moisture_level > 70 ? "Wet" : moisture_level > 30 ? "Moist" : "Dry",
        esp_timer_get_time() / 1000000LL  // Timestamp in seconds
    );
    
    // Set content type to JSON
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, response_buffer, HTTPD_RESP_USE_STRLEN);
    
    // Log the request
    ESP_LOGI(TAG, "HTTP GET request received, moisture level: %d%%", moisture_level);
    
    return ESP_OK;
}

// URI handler structure for GET / - now returns moisture data
static const httpd_uri_t moisture = {
    .uri       = "/",
    .method    = HTTP_GET,
    .handler   = moisture_get_handler,
    .user_ctx  = NULL
};

// Function to initialize ADC
static void adc_init(void)
{
    // ADC1 Init
    adc_oneshot_unit_init_cfg_t init_config1 = {
        .unit_id = ADC_UNIT,
    };
    ESP_ERROR_CHECK(adc_oneshot_new_unit(&init_config1, &adc1_handle));

    // ADC1 Config
    adc_oneshot_chan_cfg_t config = {
        .bitwidth = ADC_WIDTH,
        .atten = ADC_ATTEN,
    };
    ESP_ERROR_CHECK(adc_oneshot_config_channel(adc1_handle, ADC_CHANNEL, &config));

    // ADC1 Calibration Init
    adc_calibration_init(ADC_UNIT, ADC_ATTEN, &adc1_cali_handle);
    
    ESP_LOGI(TAG, "ADC initialized for moisture sensor on GPIO36");
}

// Function to start the HTTP server
static httpd_handle_t start_webserver(void)
{
    httpd_handle_t server = NULL;
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = 80;

    // Start the httpd server
    ESP_LOGI(TAG, "Starting server on port: '%d'", config.server_port);
    if (httpd_start(&server, &config) == ESP_OK) {
        // Set URI handlers
        ESP_LOGI(TAG, "Registering URI handlers");
        httpd_register_uri_handler(server, &moisture);
        return server;
    }

    ESP_LOGI(TAG, "Error starting server!");
    return NULL;
}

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

// HTTP server task function
void http_server_task(void *pvParameters)
{
    ESP_LOGI(TAG, "HTTP server task started");
    
    // Initialize ADC for moisture sensor
    adc_init();
    
    // Initialize WiFi
    wifi_init_sta();
    
    // Start HTTP server
    httpd_handle_t server = start_webserver();
    
    if (server != NULL) {
        ESP_LOGI(TAG, "HTTP server started successfully on port 80");
        ESP_LOGI(TAG, "Open a web browser and navigate to the ESP32's IP address to see 'Hello World'");
    } else {
        ESP_LOGE(TAG, "Failed to start HTTP server");
    }
    
    // Keep the task running
    while(1) {
        vTaskDelay(1000 / portTICK_PERIOD_MS);
    }
    
    vTaskDelete(NULL);
}

// MQTT event handler
static void mqtt_event_handler(void *handler_args, esp_event_base_t base, int32_t event_id, void *event_data)
{
    esp_mqtt_event_handle_t event = event_data;
    esp_mqtt_client_handle_t client = event->client;
    
    switch ((esp_mqtt_event_id_t)event_id) {
    case MQTT_EVENT_CONNECTED:
        ESP_LOGI(TAG, "MQTT_EVENT_CONNECTED");
        break;
    case MQTT_EVENT_DISCONNECTED:
        ESP_LOGI(TAG, "MQTT_EVENT_DISCONNECTED");
        break;
    case MQTT_EVENT_SUBSCRIBED:
        ESP_LOGI(TAG, "MQTT_EVENT_SUBSCRIBED, msg_id=%d", event->msg_id);
        break;
    case MQTT_EVENT_UNSUBSCRIBED:
        ESP_LOGI(TAG, "MQTT_EVENT_UNSUBSCRIBED, msg_id=%d", event->msg_id);
        break;
    case MQTT_EVENT_PUBLISHED:
        ESP_LOGI(TAG, "MQTT_EVENT_PUBLISHED, msg_id=%d", event->msg_id);
        break;
    case MQTT_EVENT_DATA:
        ESP_LOGI(TAG, "MQTT_EVENT_DATA");
        break;
    case MQTT_EVENT_ERROR:
        ESP_LOGI(TAG, "MQTT_EVENT_ERROR");
        break;
    default:
        ESP_LOGI(TAG, "Other event id:%d", event->event_id);
        break;
    }
}

// Initialize MQTT client
static void mqtt_init(void)
{
    const esp_mqtt_client_config_t mqtt_cfg = {
        .broker.address.uri = MQTT_BROKER_URI,
        .credentials.client_id = MQTT_CLIENT_ID,
    };

    mqtt_client = esp_mqtt_client_init(&mqtt_cfg);
    if (mqtt_client == NULL) {
        ESP_LOGE(TAG, "Failed to initialize MQTT client");
        return;
    }
    
    esp_mqtt_client_register_event(mqtt_client, ESP_EVENT_ANY_ID, mqtt_event_handler, NULL);
    esp_mqtt_client_start(mqtt_client);
    ESP_LOGI(TAG, "MQTT client started");
}

// MQTT publish task - sends moisture data every 10 minutes
void mqtt_publish_task(void *pvParameters)
{
    ESP_LOGI(TAG, "MQTT publish task started");
    
    // Wait for WiFi connection
    vTaskDelay(5000 / portTICK_PERIOD_MS);
    
    // Initialize MQTT
    mqtt_init();
    
    while (1) {
        // Read moisture sensor data
        int moisture_level = read_moisture_sensor();
        
        // Create JSON message
        char mqtt_message[256];
        snprintf(mqtt_message, sizeof(mqtt_message),
            "{"
            "\"device\":\"ESP32_Moisture_Sensor\","
            "\"moisture_percentage\":%d,"
            "\"status\":\"%s\","
            "\"timestamp\":%lld"
            "}",
            moisture_level,
            moisture_level > 70 ? "Wet" : moisture_level > 30 ? "Moist" : "Dry",
            esp_timer_get_time() / 1000000LL
        );
        
        // Publish MQTT message
        if (mqtt_client != NULL) {
            int msg_id = esp_mqtt_client_publish(mqtt_client, MQTT_TOPIC, mqtt_message, 0, 1, 0);
            ESP_LOGI(TAG, "Published MQTT message, msg_id=%d, moisture=%d%%", msg_id, moisture_level);
        } else {
            ESP_LOGW(TAG, "MQTT client not initialized, skipping publish");
        }
        
        // Wait 10 minutes before next publish
        vTaskDelay((10 * 60 * 1000) / portTICK_PERIOD_MS);
    }
    
    vTaskDelete(NULL);
}

// Function to send a single MQTT message and then sleep
static void send_moisture_data_and_sleep(void)
{
    // Initialize ADC for moisture sensor
    adc_init();
    
    // Initialize WiFi
    wifi_init_sta();
    
    // Wait a bit for WiFi connection to stabilize
    vTaskDelay(5000 / portTICK_PERIOD_MS);
    
    // Initialize MQTT
    mqtt_init();
    
    // Wait for MQTT connection
    vTaskDelay(3000 / portTICK_PERIOD_MS);
    
    // Read moisture sensor data
    int moisture_level = read_moisture_sensor();
    
    // Create JSON message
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
    
    // Publish MQTT message
    if (mqtt_client != NULL) {
        int msg_id = esp_mqtt_client_publish(mqtt_client, MQTT_TOPIC, mqtt_message, 0, 1, 0);
        ESP_LOGI(TAG, "Published MQTT message, msg_id=%d, moisture=%d%%", msg_id, moisture_level);
        
        // Wait for message to be sent
        vTaskDelay(2000 / portTICK_PERIOD_MS);
    } else {
        ESP_LOGW(TAG, "MQTT client not initialized, skipping publish");
    }
    
    // Clean up MQTT client
    if (mqtt_client != NULL) {
        esp_mqtt_client_stop(mqtt_client);
        esp_mqtt_client_destroy(mqtt_client);
    }
    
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