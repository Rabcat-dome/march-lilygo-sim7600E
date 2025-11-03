# LilyGO T-SIM7600E: Battery + HTTPS (TLS1.2)

This sketch reads battery voltage on an ESP32 ADC and performs a one-shot HTTPS GET via the SIM7600E LTE modem to:

https://apigw-qas.twss.co.th/api/mqtt/health

## Hardware assumptions
- Board: LilyGO T-SIM7600E (ESP32 + SIM7600E)
- Modem UART: ESP32 RX/TX on GPIO26/27 (update in code if your board differs)
- Optional control pins: PWRKEY=GPIO4 (active-low). RESET/DTR disabled by default.
- Battery divider: R1=100k (top), R2=100k (bottom) to ADC1 GPIO35; adjust as needed.

If your board wiring is different, edit the constants at the top of `march-lilygo-sim7600E.ino`:
- `MODEM_RX_PIN`, `MODEM_TX_PIN`, `MODEM_PWRKEY`, `MODEM_RST`, `MODEM_DTR`
- `APN`, `APN_USER`, `APN_PASS`
- `BAT_ADC_PIN`, `DEFAULT_VREF`, `R1`, `R2`

## What the sketch does
- Initializes battery ADC using `src/Battery/Battery.*` (esp_adc_cal, attenuation, averaging)
- Powers up the SIM7600E if needed, waits for registration, sets APN, opens packet domain
- Configures TLS 1.2 and SNI on SSL context 1
- Starts the HTTPS service, opens a secure session to the host, issues a GET and prints the response
- Closes the HTTPS session and continues printing battery info each second

## Build and upload (Arduino IDE)
1. Open `march-lilygo-sim7600E.ino` (Arduino IDE auto-detects the `src/` folder)
2. Select correct board (ESP32 Dev Module or LilyGO variant), port, and upload speed
3. Click Upload. Open Serial Monitor at 115200 baud.

## Notes
- APN varies by carrier. Default is `internet`. Update it to match your SIM.
+- TLS options:
+  - SD-based CA: Put `twss.pem` at the SD root (`/twss.pem`), confirm `SD_CS_PIN` (default 13). The sketch uploads it to the modem (UFS) and enables verification. If the CA cannot be found or installed, it falls back to no-verify (`authmode=0`).
- If the modem does not respond to AT, ensure adequate power and try pulsing PWRKEY (the sketch attempts this automatically).
- The HTTPS sequence uses SIMCom `AT+CHTTPS*` and `AT+CSSLCFG` commands available on SIM7600 firmware.
