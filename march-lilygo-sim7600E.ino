/*
  main.ino (was BatteryMonitor)
  ESP32 + LilyGO T-SIM7600E
  - Battery monitor via src/Battery
  - TLS on ESP32 over SIM7600 TCP transparent mode
*/

#include <Arduino.h>
#include <cstring>
#include <cstdlib>
#include <cctype>
#include "esp_system.h"
// ESP-IDF helpers
#include "esp_netif.h"
#include "esp_event.h"

// mbedTLS (native ESP-IDF TLS stack)
#include "mbedtls/ctr_drbg.h"
#include "mbedtls/entropy.h"
#include "mbedtls/error.h"
#include "mbedtls/ssl.h"
#include "mbedtls/x509_crt.h"
#include "mbedtls/net_sockets.h"

// ===== configuration (edit here) =====
const int BAT_ADC_PIN = 35; // GPIO35 (ADC1_CH7)
const int DEFAULT_VREF = 1100; // mV
const float R1 = 100000.0; // top resistor (ohm)
const float R2 = 100000.0; // bottom resistor (ohm)
// =====================================

// Build tag to verify flashed firmware version on serial log
static const char* BUILD_TAG = "TLS-Transparent-x1";
static const char* TRANSPORT_STR = "TRANSPORT=TCP-TRANSPARENT";

#include "src/Battery/Battery.h"
// (No SD/TLS used in plain HTTP example)

// ===== SIM7600E configuration (edit as needed) =====
// Assumptions: LilyGO T-SIM7600E typically routes modem UART to ESP32 IO26/IO27.
// If your board uses different pins, update these.
static const int MODEM_RX_PIN = 26; // ESP32 RX from modem TX
static const int MODEM_TX_PIN = 27; // ESP32 TX to modem RX
static const int MODEM_BAUD   = 115200;

// Optional control pins (set to -1 if not wired)
static const int MODEM_PWRKEY = 4;   // Active-Low PWRKEY on many SIMCom boards
static const int MODEM_RST    = -1;  // Active-Low RESET
static const int MODEM_DTR    = -1;  // DTR (sleep control)
static const int MODEM_PWR_ON = 23;  // Power-enable (enable 4V regulator), often GPIO23 on T-SIM7600; set -1 if not present

// Cellular APN credentials (change to your operator)
static const char* APN       = "internet"; // e.g., "internet" common default
static const char* APN_USER  = "";
static const char* APN_PASS  = "";

// HTTP target (exactly as SIMCom App Note 5.1.1 example)
static const char* HTTP_URL = "http://opinion.people.com.cn/GB/n1/2018/0815/c1003-30228758.html";
// HTTPS target for App Note 5.2.1 example (use URL form per screenshot)
static const char* HTTPS_URL = "https://apigw-qas.twss.co.th/api/mqtt/publish";
static const char* HTTPS_POST_BODY =
  "{\"topic\":\"marchtest03102025\",\"message\":{\"deviceId\":\"dev-body-01\",\"value\":456},\"qos\":0,\"retained\":false,\"apiKey\":\"ILS2024\"}";
// ====================================================

// We'll use Serial2 for the modem
HardwareSerial& MODEM = Serial2;

// Transport state
static volatile bool g_transparentMode = false;

// --- Small AT helper utilities ---
static String readLineFromModem(uint32_t timeoutMs) {
  uint32_t start = millis();
  String line;
  while ((millis() - start) < timeoutMs) {
    while (MODEM.available()) {
      char c = (char)MODEM.read();
      if (c == '\r') continue; // skip CR
      if (c == '\n') {
        if (line.length() > 0) return line;
      } else {
        line += c;
      }
    }
    delay(1);
  }
  return line; // may be partial/empty on timeout
}

static void modemFlushInput() {
  while (MODEM.available()) (void)MODEM.read();
}

static void modemSend(const String& cmd) {
  // Prepend a newline to visually separate from any preceding modem echo
  Serial.printf("\nMODEM>> %s\n", cmd.c_str());
  MODEM.print(cmd);
  MODEM.print("\r");
}

static bool waitForSubstring(const char* expect, uint32_t timeoutMs, bool echo = false) {
  uint32_t start = millis();
  String buf;
  while ((millis() - start) < timeoutMs) {
    while (MODEM.available()) {
      char c = (char)MODEM.read();
      if (echo) Serial.write(c);
      buf += c;
      if (buf.indexOf(expect) >= 0) return true;
      // keep buffer size in check
      if (buf.length() > 1024) buf.remove(0, buf.length() - 256);
    }
    delay(1);
  }
  return false;
}

static bool sendExpectOK(const String& cmd, uint32_t timeoutMs = 5000) {
  modemFlushInput();
  modemSend(cmd);
  // Be lenient: accept any occurrence of "OK"
  bool ok = waitForSubstring("OK", timeoutMs);
  if (!ok) {
    Serial.println("[AT] Timeout or no OK");
  }
  return ok;
}

static bool trySendExpectOK(const String& cmd, uint32_t timeoutMs = 3000) {
  modemFlushInput();
  modemSend(cmd);
  return waitForSubstring("OK", timeoutMs);
}

static bool waitATReady(uint32_t timeoutMs = 10000) {
  uint32_t start = millis();
  while ((millis() - start) < timeoutMs) {
    modemFlushInput();
    modemSend("AT");
    if (waitForSubstring("OK", 500)) return true;
    delay(200);
  }
  return false;
}

static void modemPowerOnSequence() {
  // Configure control pins
  if (MODEM_PWR_ON >= 0) {
    pinMode(MODEM_PWR_ON, OUTPUT);
    digitalWrite(MODEM_PWR_ON, HIGH); // enable 4V regulator to modem
  }
  if (MODEM_DTR >= 0) {
    pinMode(MODEM_DTR, OUTPUT);
    digitalWrite(MODEM_DTR, HIGH); // keep awake
  }
  if (MODEM_RST >= 0) {
    pinMode(MODEM_RST, OUTPUT);
    digitalWrite(MODEM_RST, HIGH); // inactive (active-low)
  }
  if (MODEM_PWRKEY >= 0) {
    pinMode(MODEM_PWRKEY, OUTPUT);
    digitalWrite(MODEM_PWRKEY, HIGH); // idle
  }

  // Give power rail time to stabilize
  delay(300);

  // Try to get AT first; if no response, toggle PWRKEY longer
  if (!waitATReady(1200)) {
    if (MODEM_PWRKEY >= 0) {
      Serial.println("Pulsing PWRKEY (1.8s) to turn modem ON...");
      digitalWrite(MODEM_PWRKEY, LOW);
      delay(1800);
      digitalWrite(MODEM_PWRKEY, HIGH);
    }
    // Wait for boot
    delay(4000);
  }

  // If still no AT, optionally try a short RESET pulse (if wired)
  if (!waitATReady(3000)) {
    if (MODEM_RST >= 0) {
      Serial.println("Toggling RESET (120ms low)...");
      digitalWrite(MODEM_RST, LOW);
      delay(120);
      digitalWrite(MODEM_RST, HIGH);
      delay(2000);
    }
  }
}

// Prepare modem for data session: bring RF up, register, set APN, attach (no NETOPEN yet).
static bool modemPrepareForData() {
  Serial.println("[MODEM] Preparing for data session (no NETOPEN yet)...");
  MODEM.begin(MODEM_BAUD, SERIAL_8N1, MODEM_RX_PIN, MODEM_TX_PIN);
  delay(50);
  modemPowerOnSequence();

  if (!waitATReady(10000)) {
    Serial.println("[MODEM] No AT response with RX=26,TX=27; trying swapped pins...");
    MODEM.end();
    delay(50);
    MODEM.begin(MODEM_BAUD, SERIAL_8N1, MODEM_TX_PIN, MODEM_RX_PIN); // swap
    delay(100);
    // Re-try briefly without power-cycle
    if (!waitATReady(4000)) {
      Serial.println("[MODEM] No AT response even after swapping RX/TX");
      return false;
    }
  }

  sendExpectOK("ATE0"); // disable echo
  trySendExpectOK("AT+CMEE=2"); // verbose error codes
  sendExpectOK("AT+CFUN=1");

  // SIM ready?
  for (int i = 0; i < 20; ++i) {
    modemFlushInput();
    modemSend("AT+CPIN?");
    if (waitForSubstring("READY", 500)) break;
    delay(500);
  }

  // Signal quality (informational)
  modemFlushInput();
  modemSend("AT+CSQ");
  waitForSubstring("OK", 1000);

  // Network registration wait (LTE/EPS preferred, but accept CS)
  bool registered = false;
  uint32_t regStart = millis();
  while ((millis() - regStart) < 60000 && !registered) {
    modemFlushInput();
    modemSend("AT+CEREG?\r"); // EPS registration
    String line = readLineFromModem(500);
    // Example: +CEREG: 0,1 or 0,5 registered
    if (line.indexOf("+CEREG:") >= 0 && (line.indexOf(",1") >= 0 || line.indexOf(",5") >= 0)) {
      registered = true;
      break;
    }
    // Fallback to CREG (CS)
    modemFlushInput();
    modemSend("AT+CREG?\r");
    line = readLineFromModem(500);
    if (line.indexOf("+CREG:") >= 0 && (line.indexOf(",1") >= 0 || line.indexOf(",5") >= 0)) {
      registered = true;
      break;
    }
    delay(500);
  }
  if (!registered) {
    Serial.println("[MODEM] Not registered to network");
    return false;
  }

  // APN and PDP context
  {
    String cmd = String("AT+CGDCONT=1,\"IP\",\"") + APN + "\"";
    sendExpectOK(cmd, 5000);
  }

  // Attach packet service
  for (int i = 0; i < 20; ++i) {
    if (sendExpectOK("AT+CGATT=1", 5000)) break;
    delay(1000);
  }

  Serial.println("[MODEM] Registration complete; PDP context configured.");
  return true;
}

// --- TCP transparent transport + TLS on ESP32 ---

static String modemCollectResponse(uint32_t timeoutMs = 4000, bool echo = false) {
  String buf;
  uint32_t start = millis();
  while ((millis() - start) < timeoutMs) {
    while (MODEM.available()) {
      char c = (char)MODEM.read();
      if (echo) Serial.write(c);
      buf += c;
    }
    if (buf.indexOf("OK") >= 0 || buf.indexOf("ERROR") >= 0) break;
    delay(5);
  }
  return buf;
}

static bool modemEnsureNetOpen() {
  // Close any lingering session first
  trySendExpectOK("AT+NETCLOSE", 2000);
  modemFlushInput();
  modemSend("AT+NETOPEN");
  String resp = modemCollectResponse(8000, true);
  if (resp.indexOf("OK") >= 0 || resp.indexOf("ALREADY CONNECT") >= 0) {
    if (resp.indexOf("ALREADY CONNECT") >= 0) {
      Serial.println("[MODEM] NETOPEN already active");
    }
    // Consume optional NETOPEN URC
    waitForSubstring("NETOPEN", 2000);
    return true;
  }
  Serial.printf("[MODEM] NETOPEN failed. Resp: %s\n", resp.c_str());
  return false;
}

static bool modemWaitForTcpConnect(bool& alreadyTransparent) {
  alreadyTransparent = false;
  String buf;
  uint32_t start = millis();
  while ((millis() - start) < 25000) {
    while (MODEM.available()) {
      char c = (char)MODEM.read();
      Serial.write(c);
      buf += c;
      if (buf.length() > 256) buf.remove(0, buf.length() - 128);

      if (buf.indexOf("CONNECT FAIL") >= 0) {
        Serial.println("[MODEM] CONNECT reported FAIL");
        return false;
      }

      if (buf.indexOf("ERROR") >= 0) {
        Serial.println("[MODEM] CONNECT command returned ERROR");
        return false;
      }
      if (buf.indexOf("CLOSED") >= 0) {
        Serial.println("[MODEM] Connection closed during setup");
        return false;
      }

      if (buf.indexOf("+CIPOPEN: 0,0") >= 0) {
        return true;
      }
      int idxFail = buf.indexOf("+CIPOPEN: 0,");
      if (idxFail >= 0 && buf.indexOf("+CIPOPEN: 0,0") < 0) {
        Serial.println("[MODEM] +CIPOPEN reported error");
        return false;
      }

      int idx = buf.indexOf("CONNECT");
      if (idx >= 0) {
        const char* data = buf.c_str();
        // Ensure we have a character after CONNECT
        size_t len = buf.length();
        if (len <= (size_t)(idx + 7)) continue;
        char next = data[idx + 7];
        if (next == ' ' || next == '\r' || next == '\n') {
          if (next == ' ') {
            if (len <= (size_t)(idx + 8)) continue;
            char next2 = data[idx + 8];
            if (!isdigit((unsigned char)next2) && next2 != 'O') continue; // allow digits or 'O' (OK)
          }
          alreadyTransparent = true;
          return true;
        }
      }
    }
    delay(5);
  }
  Serial.println("[MODEM] Timeout waiting for CONNECT response");
  return false;
}

static bool modemTcpTransparentConnect(const char* host, int port) {
  if (!modemPrepareForData()) return false;

  // Configure TCP stack before opening PDP session if supported
  sendExpectOK("AT+CIPCCFG=10,3,0,0,0,0");
  // Try CIPMODE, but tolerate firmware that only responds after NETOPEN
  bool cipmodeOk = sendExpectOK("AT+CIPMODE=1", 7000);
  if (!cipmodeOk) {
    Serial.println("[MODEM] CIPMODE=1 did not return immediate OK");
  }

  if (!modemEnsureNetOpen()) return false;

  // Close any previous sockets
  trySendExpectOK("AT+CIPCLOSE=0", 2000);

  String cmd = String("AT+CIPOPEN=0,\"TCP\",\"") + host + "\"," + port;
  modemFlushInput();
  modemSend(cmd);
  bool alreadyTransparent = false;
  if (!modemWaitForTcpConnect(alreadyTransparent)) {
    Serial.println("[MODEM] TCP connect failed");
    // Try to capture remote close for diagnostics
    waitForSubstring("+IPCLOSE", 2000, true);
    return false;
  }

  if (alreadyTransparent) {
    g_transparentMode = true;
    Serial.println("[MODEM] Entered TCP transparent mode (auto)");
    modemFlushInput();
  } else {
    modemFlushInput();
    modemSend("AT+CIPSEND=0");
    if (!waitForSubstring(">", 5000, true)) {
      Serial.println("[MODEM] No '>' prompt for transparent send");
      return false;
    }
    delay(50);
    g_transparentMode = true;
    Serial.println("[MODEM] Entered TCP transparent mode");
    modemFlushInput();
  }
  return true;
}

static bool modemTransparentEscapeToCommand() {
  if (!g_transparentMode) return true;
  delay(600);
  MODEM.print("+++");
  MODEM.flush();
  delay(600);
  g_transparentMode = false;
  if (waitForSubstring("OK", 3000)) return true;
  // Some firmware responds with "NO CARRIER" on escape
  return waitForSubstring("NO CARRIER", 1000);
}

static void modemTcpTransparentDisconnect() {
  if (!modemTransparentEscapeToCommand()) {
    Serial.println("[MODEM] Escape failed; attempting recovery");
  }
  trySendExpectOK("AT+CIPCLOSE=0", 3000);
  trySendExpectOK("AT+NETCLOSE", 3000);
  Serial.println("[MODEM] TCP session closed");
}

namespace tlsdetail {
struct Session {
  mbedtls_ssl_context ssl;
  mbedtls_ssl_config conf;
  mbedtls_ctr_drbg_context ctr_drbg;
  mbedtls_entropy_context entropy;
  bool ready;
};

static void init(Session& s) {
  mbedtls_ssl_init(&s.ssl);
  mbedtls_ssl_config_init(&s.conf);
  mbedtls_ctr_drbg_init(&s.ctr_drbg);
  mbedtls_entropy_init(&s.entropy);
  s.ready = false;
}

static void free(Session& s) {
  mbedtls_ssl_free(&s.ssl);
  mbedtls_ssl_config_free(&s.conf);
  mbedtls_ctr_drbg_free(&s.ctr_drbg);
  mbedtls_entropy_free(&s.entropy);
  s.ready = false;
}

static int modemSend(void* ctx, const unsigned char* buf, size_t len) {
  (void)ctx;
  if (!g_transparentMode) return MBEDTLS_ERR_NET_CONN_RESET;
  size_t written = MODEM.write(buf, len);
  MODEM.flush();
  return (int)written;
}

static int modemRecv(void* ctx, unsigned char* buf, size_t len) {
  (void)ctx;
  if (!g_transparentMode) return MBEDTLS_ERR_NET_CONN_RESET;
  uint32_t start = millis();
  size_t got = 0;
  while ((millis() - start) < 5000) {
    while (MODEM.available() && got < len) {
      int b = MODEM.read();
      if (b >= 0) buf[got++] = (uint8_t)b;
    }
    if (got > 0) return (int)got;
    delay(5);
  }
  return MBEDTLS_ERR_SSL_WANT_READ;
}

static bool handshake(Session& s, const char* host, bool verifyPeer) {
  const char* pers = "sim7600-transparent";
  int ret = mbedtls_ctr_drbg_seed(&s.ctr_drbg, mbedtls_entropy_func, &s.entropy,
                                  (const unsigned char*)pers, strlen(pers));
  if (ret != 0) {
    Serial.printf("[TLS] ctr_drbg_seed failed: -0x%x\n", -ret);
    return false;
  }
  ret = mbedtls_ssl_config_defaults(&s.conf,
                                    MBEDTLS_SSL_IS_CLIENT,
                                    MBEDTLS_SSL_TRANSPORT_STREAM,
                                    MBEDTLS_SSL_PRESET_DEFAULT);
  if (ret != 0) {
    Serial.printf("[TLS] config_defaults failed: -0x%x\n", -ret);
    return false;
  }

  mbedtls_ssl_conf_authmode(&s.conf, verifyPeer ? MBEDTLS_SSL_VERIFY_REQUIRED : MBEDTLS_SSL_VERIFY_NONE);
  mbedtls_ssl_conf_rng(&s.conf, mbedtls_ctr_drbg_random, &s.ctr_drbg);

  ret = mbedtls_ssl_setup(&s.ssl, &s.conf);
  if (ret != 0) {
    Serial.printf("[TLS] ssl_setup failed: -0x%x\n", -ret);
    return false;
  }

  if (host) {
    ret = mbedtls_ssl_set_hostname(&s.ssl, host);
    if (ret != 0) {
      Serial.printf("[TLS] set_hostname failed: -0x%x\n", -ret);
      return false;
    }
  }

  mbedtls_ssl_set_bio(&s.ssl, NULL, modemSend, modemRecv, NULL);

  do {
    ret = mbedtls_ssl_handshake(&s.ssl);
    if (ret == MBEDTLS_ERR_SSL_WANT_READ || ret == MBEDTLS_ERR_SSL_WANT_WRITE) continue;
    if (ret != 0) {
      Serial.printf("[TLS] handshake failed: -0x%x\n", -ret);
      return false;
    }
  } while (ret != 0);

  s.ready = true;
  Serial.println("[TLS] Handshake complete");
  return true;
}
} // namespace tlsdetail

static bool httpsPostOverTransparent(const char* httpsUrl, const char* body, bool verifyPeer) {
  String url(httpsUrl);
  if (!url.startsWith("https://")) {
    Serial.println("[TLS] URL must start with https://");
    return false;
  }
  String rest = url.substring(strlen("https://"));
  int slash = rest.indexOf('/');
  String host = (slash >= 0) ? rest.substring(0, slash) : rest;
  String path = (slash >= 0) ? rest.substring(slash) : String("/");
  int colon = host.indexOf(':');
  int port = 443;
  if (colon >= 0) {
    port = atoi(host.substring(colon + 1).c_str());
    host = host.substring(0, colon);
  }

  if (!modemTcpTransparentConnect(host.c_str(), port)) {
    return false;
  }

  tlsdetail::Session session;
  tlsdetail::init(session);
  bool ok = tlsdetail::handshake(session, host.c_str(), verifyPeer);
  if (!ok) {
    tlsdetail::free(session);
    modemTcpTransparentDisconnect();
    return false;
  }

  size_t bodyLen = body ? strlen(body) : 0;

  String req;
  req.reserve(256 + bodyLen);
  req += "POST ";
  req += path;
  req += " HTTP/1.1\r\nHost: ";
  req += host;
  req += "\r\nUser-Agent: ESP32-TCP-Transparent\r\nContent-Type: application/json\r\n";
  req += "Content-Length: ";
  req += (unsigned long)bodyLen;
  req += "\r\nConnection: close\r\n\r\n";
  if (bodyLen > 0) {
    req += body;
  }

  int ret = mbedtls_ssl_write(&session.ssl, (const unsigned char*)req.c_str(), req.length());
  if (ret <= 0) {
    Serial.printf("[TLS] write failed: -0x%x\n", -ret);
    tlsdetail::free(session);
    modemTcpTransparentDisconnect();
    return false;
  }

  uint8_t buf[512];
  uint32_t start = millis();
  bool connectionClosed = false;
  String headerTail;
  headerTail.reserve(8);
  String headerBuffer;
  headerBuffer.reserve(512);
  bool headerDone = false;
  bool chunked = false;
  bool chunkStateInitialized = false;
  enum class ChunkState { Size, Data, CrLf, Finished };
  ChunkState chunkState = ChunkState::Size;
  size_t chunkRemaining = 0;
  String chunkSizeStr;
  chunkSizeStr.reserve(16);
  bool chunkLineIgnore = false;
  auto appendHeaderChar = [&](char c) {
    headerBuffer += c;
    if (headerBuffer.length() > 1024) {
      headerBuffer.remove(0, headerBuffer.length() - 1024);
    }
    headerTail += c;
    if (headerTail.length() > 4) {
      headerTail.remove(0, headerTail.length() - 4);
    }
    if (headerTail.endsWith("\r\n\r\n")) {
      headerDone = true;
    }
  };
  while ((millis() - start) < 20000) {
    ret = mbedtls_ssl_read(&session.ssl, buf, sizeof(buf));
    if (ret == MBEDTLS_ERR_SSL_WANT_READ || ret == MBEDTLS_ERR_SSL_WANT_WRITE) {
      delay(10);
      continue;
    }
    if (ret == 0) {
      connectionClosed = true;
      break; // connection closed cleanly
    }
    if (ret < 0) {
      Serial.printf("[TLS] read failed: -0x%x\n", -ret);
      break;
    }
    for (int i = 0; i < ret; ++i) {
      char c = (char)buf[i];
      if (!headerDone) {
        appendHeaderChar(c);
        Serial.write((uint8_t)c);
        continue;
      }

      if (!chunkStateInitialized) {
        String headerLower = headerBuffer;
        headerLower.toLowerCase();
        chunked = headerLower.indexOf("transfer-encoding: chunked") >= 0;
        chunkStateInitialized = true;
        chunkState = ChunkState::Size;
        chunkRemaining = 0;
        chunkSizeStr = "";
        chunkLineIgnore = false;
      }

      if (!chunked) {
        Serial.write((uint8_t)c);
      } else {
        switch (chunkState) {
          case ChunkState::Size:
            if (c == '\r') {
              // ignore
            } else if (c == '\n') {
              unsigned long sz = strtoul(chunkSizeStr.c_str(), nullptr, 16);
              chunkSizeStr = "";
              chunkLineIgnore = false;
              if (sz == 0) {
                chunkState = ChunkState::Finished;
              } else {
                chunkRemaining = sz;
                chunkState = ChunkState::Data;
              }
            } else {
              if (chunkLineIgnore) {
                // ignore extensions
              } else if (c == ';') {
                chunkLineIgnore = true;
              } else if (isxdigit((unsigned char)c)) {
                chunkSizeStr += c;
              }
            }
            break;
          case ChunkState::Data:
            if (chunkRemaining > 0) {
              Serial.write((uint8_t)c);
              if (--chunkRemaining == 0) {
                chunkState = ChunkState::CrLf;
              }
            }
            break;
          case ChunkState::CrLf:
            if (c == '\n') {
              chunkState = ChunkState::Size;
            }
            break;
          case ChunkState::Finished:
            // ignore trailers (headers after chunk)
            break;
        }
      }
    }

    // If chunked transfer has signaled end (size 0) and we're not expecting CRLF,
    // break after draining the final CRLF.
    if (chunked && chunkState == ChunkState::Finished) {
      connectionClosed = true;
      break;
    }
  }
  Serial.println();

  if (!connectionClosed) {
    Serial.println("[TLS] Body read ended due to timeout or error");
  } else {
    Serial.println("[TLS] Body complete");
  }

  mbedtls_ssl_close_notify(&session.ssl);
  tlsdetail::free(session);
  modemTcpTransparentDisconnect();
  return connectionClosed;
}

static void printBootBanner() {
  Serial.println("\n=== Board starting ===");
  Serial.printf("[BUILD] %s\n", BUILD_TAG);
  Serial.printf("[MODE] %s\n", TRANSPORT_STR);
  Serial.flush();
}

void setup() {
  Serial.begin(115200);
  // Give host monitor a moment to attach; print banner twice for visibility
  delay(800);
  printBootBanner();
  delay(400);
  printBootBanner();

  // Print reset reason for debugging
  esp_reset_reason_t r = esp_reset_reason();
  Serial.printf("Reset reason: %d\n", (int)r);

  // --- Battery check (print once) ---
  // Initialize ADC characterization for battery reads (pass config)
  batteryInit(BAT_ADC_PIN, DEFAULT_VREF, R1, R2);
  {
    float battery_mv = readBattery_mV(BAT_ADC_PIN, 8);
    float battery_v = battery_mv / 1000.0f;
    int pct = voltageToPercent(battery_v);
    Serial.printf("Battery: %.0f mV (%.3f V)   %d %%\n", battery_mv, battery_v, pct);
  }

  // Initialize ESP-IDF network stack (not strictly required here but harmless)
  esp_err_t e1 = esp_netif_init();
  if (e1 == ESP_OK) {
    Serial.println("[NETIF] esp_netif_init OK");
  } else if (e1 == ESP_ERR_INVALID_STATE) {
    Serial.println("[NETIF] esp_netif already initialized");
  } else {
    Serial.printf("[NETIF] esp_netif_init err=0x%x\n", (unsigned)e1);
  }
  esp_err_t e2 = esp_event_loop_create_default();
  if (e2 == ESP_OK) {
    Serial.println("[NETIF] event loop created");
  } else if (e2 == ESP_ERR_INVALID_STATE) {
    Serial.println("[NETIF] event loop already exists");
  } else {
    Serial.printf("[NETIF] event loop create err=0x%x\n", (unsigned)e2);
  }

  // --- Bring up TCP transparent channel and perform HTTPS POST using ESP32 TLS ---
  Serial.println("\n[MODEM] Bringing up TCP transparent channel with TLS on ESP32...");
  bool ok = httpsPostOverTransparent(HTTPS_URL, HTTPS_POST_BODY, false /*verifyPeer*/);
  Serial.printf("[MODEM] HTTPS POST %s\n", ok ? "success" : "failed");
}

void loop() {
  // No repeated battery print; run idle.
  delay(1000);
}
