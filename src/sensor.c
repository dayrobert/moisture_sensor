#include <stdio.h>
#include <string.h>
#include "esp_adc/adc_oneshot.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_log.h"
#include "constants.h"
#include "sensor.h"

static const char *TAG = _APP_NAME;

static adc_oneshot_unit_handle_t adc1_handle;
static adc_cali_handle_t adc1_cali_handle = NULL;

// ADC Configuration for XD-20 Moisture Sensor
#define ADC_UNIT            ADC_UNIT_1
#define ADC_CHANNEL         ADC_CHANNEL_0  // GPIO36 (VP) - Change if using different pin
#define ADC_ATTEN           ADC_ATTEN_DB_12  // 0-3.3V range
#define ADC_WIDTH           ADC_BITWIDTH_12  // 12-bit resolution (0-4095)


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

// Function to read moisture sensor value
int read_moisture_sensor(void)
{
    int adc_raw;
    int voltage;
    
    // Initialize ADC for moisture sensor
    adc_init();
    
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
