#ifndef SENSOR_H_H
#define SENSOR_H_H

// Moisture sensor calibration values (adjust based on your sensor)
#define MOISTURE_WET_VALUE   1200  // ADC reading when sensor is in water
#define MOISTURE_DRY_VALUE   3000  // ADC reading when sensor is in dry air


int read_moisture_sensor(void);

#endif // SENSOR_H_H
