#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_sleep.h"
#include "constants.h"
#include "sensor.h"
#include "mqtt_client.h"
#include "mqtt_helper.h"

static const char *TAG = _APP_NAME;

// MQTT client handle
static esp_mqtt_client_handle_t mqtt_client = NULL;

// MQTT Configuration
#define MQTT_BROKER_URI "mqtt://192.168.6.115:1883"  // Change to your MQTT broker
#define MQTT_TOPIC      "moisture/sensor/data"
#define MQTT_CLIENT_ID  "esp32_moisture_sensor"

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

void mqtt_send_data( const char* mqtt_message ){
    // Initialize MQTT
    mqtt_init();
    
    // Wait for MQTT connection
    vTaskDelay(3000 / portTICK_PERIOD_MS);
        
    // Publish MQTT message
    if (mqtt_client != NULL) {
        int msg_id = esp_mqtt_client_publish(mqtt_client, MQTT_TOPIC, mqtt_message, 0, 1, 0);
        ESP_LOGI(TAG, "Published MQTT message, msg_id=%d", msg_id);
        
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
}
