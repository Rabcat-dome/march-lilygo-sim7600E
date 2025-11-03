#include "Battery.h"
#include "esp_adc_cal.h"
#include "driver/adc.h"

// Note: configuration variables (BAT_ADC_PIN, DEFAULT_VREF, R1, R2)
// are defined in the sketch (main.ino) so you can change them there.

static esp_adc_cal_characteristics_t adc_chars;
// stored config set by batteryInit
static int cfg_pin = 35;
static int cfg_vref = 1100;
static float cfg_r1 = 100000.0f;
static float cfg_r2 = 100000.0f;

void batteryInit(int pin, int vref_mV, float r1, float r2) {
  cfg_pin = pin;
  cfg_vref = vref_mV;
  cfg_r1 = r1;
  cfg_r2 = r2;

  // Configure ADC attenuation and resolution for Arduino core
  analogSetPinAttenuation(cfg_pin, ADC_11db);
  analogReadResolution(12); // 0..4095

  // Characterize ADC (raw -> mV)
  esp_adc_cal_characterize(ADC_UNIT_1, ADC_ATTEN_DB_11, ADC_WIDTH_BIT_12, cfg_vref, &adc_chars);
}

float readBattery_mV(uint8_t pin, int samples) {
  uint8_t usePin = (pin == 0) ? cfg_pin : pin; // treat 0 as 'use configured pin'
  long sum = 0;
  for (int i = 0; i < samples; ++i) {
    int raw = analogRead(usePin);
    sum += raw;
    delay(10);
  }
  int rawAvg = sum / samples;
  uint32_t adc_mv = esp_adc_cal_raw_to_voltage(rawAvg, &adc_chars); // mV at ADC pin
  float battery_mv = (float)adc_mv * (cfg_r1 + cfg_r2) / cfg_r2;
  return battery_mv;
}

int voltageToPercent(float v) {
  // Simple linear approximation for single-cell Li-ion
  if (v <= 3.0f) return 0;
  if (v >= 4.2f) return 100;
  return (int)((v - 3.0f) / (4.2f - 3.0f) * 100.0f);
}
