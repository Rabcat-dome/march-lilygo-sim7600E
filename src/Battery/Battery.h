// lib/Battery/src/Battery.h
#ifndef BATTERY_H
#define BATTERY_H

#include <Arduino.h>


// Initialize ADC characterization and set configuration
// Call batteryInit(pin, vref_mV, r1, r2) from your sketch before reading.
void batteryInit(int pin, int vref_mV, float r1, float r2);

// Read battery and return millivolts (mV). Provide pin (or use configured pin).
float readBattery_mV(uint8_t pin, int samples = 8);

// Convert single-cell Li-ion voltage to approximate percent
int voltageToPercent(float v);

#endif // BATTERY_H
