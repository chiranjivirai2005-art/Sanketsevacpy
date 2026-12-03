/*
 * SanketSeva ESP32 firmware
 *
 * Realtime Database schema used by the website:
 *   devices/gasguard-001/sensors/{gas,smoke,temperature,humidity,flame}
 *   devices/gasguard-001/actuators/{valve,powerCut,fan,buzzer,extinguisher}
 *
 * IMPORTANT:
 * - Copy credentials.example.h to credentials.h beside this sketch and set
 *   the Wi-Fi and dedicated Firebase device account values there.
 * - Confirm every GPIO and relay polarity against your actual board/module.
 * - MQ analog output must never exceed the ESP32 ADC input limit (3.3 V).
 * - Do not connect ESP32 pins directly to mains voltage, a gas valve, or a pump.
 *   Use correctly rated isolated drivers/relays and have mains wiring installed
 *   by a qualified electrician. Prototype and test with loads disconnected.
 */

#define ENABLE_USER_AUTH
#define ENABLE_DATABASE

#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <FirebaseClient.h>
#include <ArduinoJson.h>
#include <DHT.h>
#include <time.h>
#include "credentials.h"

// -----------------------------------------------------------------------------
// 1) Credentials and database
// -----------------------------------------------------------------------------
// Use a dedicated Firebase Authentication user for the device. Keep credentials
// in the ignored local credentials.h file, not in this sketch.
static const char DEVICE_ID[] = "gasguard-001";

// -----------------------------------------------------------------------------
// 2) Wiring configuration -- change these to match your physical wiring
// -----------------------------------------------------------------------------
static constexpr uint8_t PIN_MQ6_GAS_ADC = 34;       // ADC1 input
static constexpr uint8_t PIN_MQ2_SMOKE_ADC = 35;     // ADC1 input
static constexpr uint8_t PIN_FLAME_DIGITAL = 27;
static constexpr uint8_t PIN_DHT_DATA = 4;
static constexpr uint8_t DHT_MODEL = DHT11;

static constexpr uint8_t PIN_RELAY_VALVE = 16;
static constexpr uint8_t PIN_RELAY_POWER_CUT = 17;
static constexpr uint8_t PIN_RELAY_FAN = 18;
static constexpr uint8_t PIN_RELAY_BUZZER = 19;
static constexpr uint8_t PIN_RELAY_EXTINGUISHER = 23;

// Set these to match sensors physically connected to the pins above. Analog and
// digital inputs cannot reliably detect whether a module is unplugged.
static constexpr bool SENSOR_MQ6_ENABLED = true;
static constexpr bool SENSOR_MQ2_ENABLED = true;
static constexpr bool SENSOR_FLAME_ENABLED = true;
// DHT22 temperature/humidity are enabled automatically only after valid reads.

// Relay polarity for this installation.
static constexpr bool RELAY_VALVE_ACTIVE_LOW = true;
static constexpr bool RELAY_LIGHT_ACTIVE_LOW = false;
static constexpr bool RELAY_EXHAUST_ACTIVE_LOW = false;
static constexpr bool RELAY_BUZZER_ACTIVE_LOW = true;
static constexpr bool RELAY_EXTINGUISHER_ACTIVE_LOW = true;
// The flame detector asserts LOW when flame is detected.
static constexpr bool FLAME_ACTIVE_LOW = true;

// -----------------------------------------------------------------------------
// 3) Safety / sensor configuration
// -----------------------------------------------------------------------------
// These are raw ADC counts after scaling the ESP32's 0..4095 reading to 0..1023.
// They must be calibrated for the actual sensor, board, and installation.
static constexpr int DEFAULT_GAS_WARNING = 400;
static constexpr int DEFAULT_GAS_DANGER = 500;
static constexpr int DEFAULT_SMOKE_DANGER = 300;
static constexpr float DEFAULT_TEMP_WARNING_C = 50.0f;
static constexpr float DEFAULT_TEMP_DANGER_C = 60.0f;

static constexpr uint32_t SENSOR_SAMPLE_MS = 2500;  // DHT22 needs slow sampling
static constexpr uint32_t COMMAND_POLL_MS = 1200;
static constexpr uint32_t SENSOR_WARMUP_MS = 60000;
static constexpr uint32_t SENSOR_STALE_MS = 15000;
static constexpr uint32_t WIFI_RETRY_MS = 10000;
static constexpr uint32_t FIREBASE_RETRY_MS = 5000;
static constexpr uint32_t SAFETY_SETTINGS_POLL_MS = 10000;
static constexpr uint8_t ADC_AVERAGE_SAMPLES = 8;
static constexpr int ADC_MAX_VALUE = 4095;

// -----------------------------------------------------------------------------
// Firebase client
// -----------------------------------------------------------------------------
UserAuth user_auth(FIREBASE_API_KEY, FIREBASE_DEVICE_EMAIL, FIREBASE_DEVICE_PASSWORD);
FirebaseApp firebase_app;
WiFiClientSecure ssl_client;
using AsyncClient = AsyncClientClass;
AsyncClient firebase_client(ssl_client);
RealtimeDatabase database;

DHT dht(PIN_DHT_DATA, DHT_MODEL);

struct ActuatorStates {
  bool valveOpen = false;       // false means CLOSED
  bool powerOn = false;         // Existing powerCut command controls the GPIO17 light relay
  bool fanOn = false;
  bool buzzerOn = false;
  bool extinguisherOn = false;
};

struct SafetySettings {
  int gasWarning = DEFAULT_GAS_WARNING;
  int gasDanger = DEFAULT_GAS_DANGER;
  int smokeDanger = DEFAULT_SMOKE_DANGER;
  float temperatureWarning = DEFAULT_TEMP_WARNING_C;
  float temperatureDanger = DEFAULT_TEMP_DANGER_C;
  bool autoPowerCutOnLeak = true;
  bool autoPowerCutOnFire = true;
  bool autoPowerCutOnSmoke = true;
  bool emergency = false;
};

ActuatorStates actuators;
SafetySettings safety;

uint32_t bootMs = 0;
uint32_t lastSensorSampleMs = 0;
uint32_t lastCommandPollMs = 0;
uint32_t lastSafetySettingsPollMs = 0;
uint32_t lastTelemetryAttemptSampleMs = 0;
uint32_t lastWiFiAttemptMs = 0;
uint32_t lastFirebaseAttemptMs = 0;
uint32_t lastGoodDhtMs = 0;
bool telemetryHasValidDht = false;
bool wasWiFiConnected = false;
bool wasFirebaseReady = false;
bool waitingForNtpLogged = false;
bool ntpSyncLogged = false;
float currentTemperatureC = NAN;
float currentHumidity = NAN;
int currentGasAdc = 0;
int currentSmokeAdc = 0;
bool currentFlameDetected = false;
bool actuatorsPathNeedsRepublish = false;

String deviceRoot() {
  return String("/devices/") + DEVICE_ID;
}

String devicePath(const char *child) {
  return deviceRoot() + "/" + child;
}

void logFirebaseError(const char *operation) {
  const int code = firebase_client.lastError().code();
  if (code != 0) {
    Serial.printf("Firebase %s failed (%d): %s\n", operation, code,
      firebase_client.lastError().message().c_str());
  } else {
    Serial.printf("Firebase %s failed; client returned no error details.\n", operation);
  }
}

void setRelay(uint8_t pin, bool enabled, bool activeLow) {
  const uint8_t onLevel = activeLow ? LOW : HIGH;
  const uint8_t offLevel = activeLow ? HIGH : LOW;
  digitalWrite(pin, enabled ? onLevel : offLevel);
}

void writeActuatorsToPins() {
  setRelay(PIN_RELAY_VALVE, actuators.valveOpen, RELAY_VALVE_ACTIVE_LOW);
  setRelay(PIN_RELAY_POWER_CUT, actuators.powerOn, RELAY_LIGHT_ACTIVE_LOW);
  setRelay(PIN_RELAY_FAN, actuators.fanOn, RELAY_EXHAUST_ACTIVE_LOW);
  setRelay(PIN_RELAY_BUZZER, actuators.buzzerOn, RELAY_BUZZER_ACTIVE_LOW);
  setRelay(PIN_RELAY_EXTINGUISHER, actuators.extinguisherOn, RELAY_EXTINGUISHER_ACTIVE_LOW);
}

void initializeSafeOutputs() {
  // Set safe electrical levels before switching relay GPIOs to output mode.
  struct RelayOutput {
    uint8_t pin;
    bool activeLow;
  };
  const RelayOutput relays[] = {
    {PIN_RELAY_VALVE, RELAY_VALVE_ACTIVE_LOW},
    {PIN_RELAY_POWER_CUT, RELAY_LIGHT_ACTIVE_LOW},
    {PIN_RELAY_FAN, RELAY_EXHAUST_ACTIVE_LOW},
    {PIN_RELAY_BUZZER, RELAY_BUZZER_ACTIVE_LOW},
    {PIN_RELAY_EXTINGUISHER, RELAY_EXTINGUISHER_ACTIVE_LOW}
  };
  for (const RelayOutput &relay : relays) {
    const uint8_t offLevel = relay.activeLow ? HIGH : LOW;
    const uint8_t pin = relay.pin;
    digitalWrite(pin, offLevel);
    pinMode(pin, OUTPUT);
    digitalWrite(pin, offLevel);
  }
  // Start the gas valve and GPIO17 light relay OFF. Do not auto-open gas during boot.
  actuators = ActuatorStates{};
  writeActuatorsToPins();
}

int readAveragedAdc(uint8_t pin) {
  uint32_t total = 0;
  for (uint8_t i = 0; i < ADC_AVERAGE_SAMPLES; ++i) {
    total += analogRead(pin);
    delay(2);
  }
  const uint32_t average = total / ADC_AVERAGE_SAMPLES;
  return static_cast<int>((average * 1023UL + ADC_MAX_VALUE / 2) / ADC_MAX_VALUE);
}

bool readFlameSensor() {
  const int raw = digitalRead(PIN_FLAME_DIGITAL);
  return FLAME_ACTIVE_LOW ? raw == LOW : raw == HIGH;
}

bool connectWiFi() {
  if (WiFi.status() == WL_CONNECTED) {
    if (!wasWiFiConnected) {
      wasWiFiConnected = true;
      Serial.print("Wi-Fi connected. ESP32 IP: ");
      Serial.println(WiFi.localIP());
    }
    return true;
  }
  wasWiFiConnected = false;
  const uint32_t now = millis();
  if (now - lastWiFiAttemptMs < WIFI_RETRY_MS) return false;
  lastWiFiAttemptMs = now;
  const wl_status_t status = WiFi.status();
  if (status == WL_CONNECT_FAILED) {
    Serial.println("Wi-Fi connection failed; checking credentials and retrying.");
  } else if (status == WL_NO_SSID_AVAIL) {
    Serial.println("Wi-Fi connection failed: configured network is not available.");
  }
  Serial.printf("Connecting to Wi-Fi: %s\n", WIFI_SSID);
  WiFi.disconnect();
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  return false;
}

bool firebaseReady() {
  if (firebase_app.ready()) {
    if (!wasFirebaseReady) {
      wasFirebaseReady = true;
      Serial.println("Firebase authentication connected successfully.");
    }
    return true;
  }
  wasFirebaseReady = false;
  const uint32_t now = millis();
  if (WiFi.status() == WL_CONNECTED && now - lastFirebaseAttemptMs >= FIREBASE_RETRY_MS) {
    lastFirebaseAttemptMs = now;
    Serial.println("Firebase authentication is not ready; retrying.");
  }
  return false;
}

void loadSafetySettings() {
  const String json = database.get<String>(firebase_client, devicePath("safety"));
  if (firebase_client.lastError().code() != 0) {
    logFirebaseError("read safety settings");
    return;
  }
  if (json.length() == 0 || json == "null") {
    Serial.println("Safety settings fetch completed: no cloud settings; retaining compiled defaults.");
    return;
  }

  JsonDocument doc;
  if (deserializeJson(doc, json)) {
    Serial.println("Could not parse Firebase safety settings; keeping compiled defaults.");
    return;
  }
  safety.gasWarning = doc["gasWarningThreshold"] | safety.gasWarning;
  safety.gasDanger = doc["gasDangerThreshold"] | safety.gasDanger;
  safety.smokeDanger = doc["smokeDangerThreshold"] | safety.smokeDanger;
  safety.temperatureWarning = doc["temperatureWarningThreshold"] | safety.temperatureWarning;
  safety.temperatureDanger = doc["temperatureDangerThreshold"] | safety.temperatureDanger;
  safety.autoPowerCutOnLeak = doc["autoPowerCutOnLeak"] | safety.autoPowerCutOnLeak;
  safety.autoPowerCutOnFire = doc["autoPowerCutOnFire"] | safety.autoPowerCutOnFire;
  safety.autoPowerCutOnSmoke = doc["autoPowerCutOnSmoke"] | safety.autoPowerCutOnSmoke;
  safety.emergency = doc["emergency"] | false;
  if (doc["mode"].is<const char *>()) {
    safety.emergency = safety.emergency || String(doc["mode"].as<const char *>()) == "EMERGENCY";
  }
  Serial.printf(
    "Safety settings fetched: gas warning=%d, gas danger=%d, smoke danger=%d, "
    "temperature warning=%.1f C, temperature danger=%.1f C, auto-cut leak/fire/smoke=%s/%s/%s, emergency=%s\n",
    safety.gasWarning, safety.gasDanger, safety.smokeDanger,
    safety.temperatureWarning, safety.temperatureDanger,
    safety.autoPowerCutOnLeak ? "ON" : "OFF",
    safety.autoPowerCutOnFire ? "ON" : "OFF",
    safety.autoPowerCutOnSmoke ? "ON" : "OFF",
    safety.emergency ? "ON" : "OFF");
}

void applySafetyInterlocks() {
  const bool gasDanger = SENSOR_MQ6_ENABLED && currentGasAdc >= safety.gasDanger;
  const bool smokeDanger = SENSOR_MQ2_ENABLED && currentSmokeAdc >= safety.smokeDanger;
  const bool flameDanger = SENSOR_FLAME_ENABLED && currentFlameDetected;
  const bool temperatureDanger = telemetryHasValidDht && currentTemperatureC >= safety.temperatureDanger;
  const bool sensorStale = telemetryHasValidDht && millis() - lastGoodDhtMs > SENSOR_STALE_MS;
  const bool anyHazard = gasDanger || smokeDanger || flameDanger || temperatureDanger || safety.emergency;
  if (!anyHazard) {
    if (sensorStale && actuators.valveOpen) {
      actuators.valveOpen = false;
      writeActuatorsToPins();
      actuatorsPathNeedsRepublish = true;
      Serial.println("SAFETY INTERLOCK: stale sensor readings; gas valve closed.");
    }
    if (SENSOR_MQ6_ENABLED && currentGasAdc >= safety.gasWarning &&
        currentGasAdc < safety.gasDanger && !actuators.fanOn) {
      actuators.fanOn = true;
      writeActuatorsToPins();
      actuatorsPathNeedsRepublish = true;
      Serial.println("AUTO ACTION completed: gas warning detected; exhaust fan turned ON.");
    }
    return;
  }

  bool changed = false;
  if (actuators.valveOpen) { actuators.valveOpen = false; changed = true; }

  const bool cutPower = safety.emergency ||
    (gasDanger && safety.autoPowerCutOnLeak) ||
    (flameDanger && safety.autoPowerCutOnFire) ||
    (smokeDanger && safety.autoPowerCutOnSmoke);
  if (cutPower && actuators.powerOn) { actuators.powerOn = false; changed = true; }
  if (!actuators.fanOn) { actuators.fanOn = true; changed = true; }
  if (!actuators.buzzerOn) { actuators.buzzerOn = true; changed = true; }
  if (flameDanger && !actuators.extinguisherOn) {
    actuators.extinguisherOn = true;
    changed = true;
  }

  if (changed) {
    writeActuatorsToPins();
    actuatorsPathNeedsRepublish = true;
    Serial.printf(
      "SAFETY INTERLOCK completed: hazard gas=%s smoke=%s flame=%s temperature=%s emergency=%s; "
      "valve=CLOSED, powerCut=%s, fan=ON, buzzer=ON, extinguisher=%s.\n",
      gasDanger ? "YES" : "NO", smokeDanger ? "YES" : "NO",
      flameDanger ? "YES" : "NO", temperatureDanger ? "YES" : "NO",
      safety.emergency ? "YES" : "NO",
      cutPower ? "OFF" : (actuators.powerOn ? "ON" : "UNCHANGED"),
      flameDanger ? "ON" : (actuators.extinguisherOn ? "ON" : "UNCHANGED"));
  }
}

bool sensorsReadyForGasOpen() {
  return SENSOR_MQ6_ENABLED && SENSOR_MQ2_ENABLED && SENSOR_FLAME_ENABLED && telemetryHasValidDht &&
    millis() - bootMs >= SENSOR_WARMUP_MS &&
    millis() - lastGoodDhtMs <= SENSOR_STALE_MS &&
    currentGasAdc < safety.gasDanger &&
    currentSmokeAdc < safety.smokeDanger &&
    !currentFlameDetected &&
    currentTemperatureC < safety.temperatureDanger &&
    !safety.emergency;
}

void sampleSensors() {
  if (SENSOR_MQ6_ENABLED) currentGasAdc = readAveragedAdc(PIN_MQ6_GAS_ADC);
  if (SENSOR_MQ2_ENABLED) currentSmokeAdc = readAveragedAdc(PIN_MQ2_SMOKE_ADC);
  if (SENSOR_FLAME_ENABLED) currentFlameDetected = readFlameSensor();

  // DHT22 readings are sampled slowly; hold the most recent genuine reading.
  const float temperature = dht.readTemperature();
  const float humidity = dht.readHumidity();
  if (isfinite(temperature) && isfinite(humidity)) {
    currentTemperatureC = temperature;
    currentHumidity = humidity;
    telemetryHasValidDht = true;
    lastGoodDhtMs = millis();
  } else {
    Serial.printf("DHT22 invalid (temperature=%s, humidity=%s); temperature/humidity will be omitted while other enabled sensors continue.\n",
      isfinite(temperature) ? String(temperature, 1).c_str() : "NaN",
      isfinite(humidity) ? String(humidity, 1).c_str() : "NaN");
  }
  Serial.printf("Sensor sample completed: gas=%s, smoke=%s, flame=%s, temperature=%s, humidity=%s\n",
    SENSOR_MQ6_ENABLED ? String(currentGasAdc).c_str() : "disabled",
    SENSOR_MQ2_ENABLED ? String(currentSmokeAdc).c_str() : "disabled",
    SENSOR_FLAME_ENABLED ? (currentFlameDetected ? "DETECTED" : "clear") : "disabled",
    telemetryHasValidDht ? String(currentTemperatureC, 1).c_str() : "unavailable",
    telemetryHasValidDht ? String(currentHumidity, 1).c_str() : "unavailable");
}

uint64_t epochMilliseconds() {
  const time_t epochSeconds = time(nullptr);
  // Uptime milliseconds are not Unix timestamps; wait for NTP synchronization.
  if (epochSeconds < 1700000000) return 0;
  if (!ntpSyncLogged) {
    ntpSyncLogged = true;
    Serial.println("NTP time synchronization completed.");
  }
  return static_cast<uint64_t>(epochSeconds) * 1000ULL + (millis() % 1000);
}

bool publishSensorTelemetry() {
  const uint64_t timestamp = epochMilliseconds();
  if (timestamp == 0) {
    if (!waitingForNtpLogged) {
      Serial.println("Telemetry publish waiting: NTP time is not synchronized.");
      waitingForNtpLogged = true;
    }
    return false;
  }
  waitingForNtpLogged = false;
  JsonWriter writer;
  object_t sensors;
  bool hasReading = false;

  if (SENSOR_MQ6_ENABLED) {
    object_t reading, timeNode, node;
    writer.create(reading, "value", currentGasAdc);
    writer.create(timeNode, "timestamp", timestamp);
    writer.join(node, 2, reading, timeNode);
    writer.create(sensors, "gas", node);
    hasReading = true;
  }
  if (SENSOR_MQ2_ENABLED) {
    object_t reading, detected, timeNode, valueNode, node;
    writer.create(reading, "value", currentSmokeAdc);
    writer.create(detected, "detected", currentSmokeAdc >= safety.smokeDanger);
    writer.join(valueNode, 2, reading, detected);
    writer.create(timeNode, "timestamp", timestamp);
    writer.join(node, 2, valueNode, timeNode);
    writer.create(sensors, "smoke", node);
    hasReading = true;
  }
  if (telemetryHasValidDht && millis() - lastGoodDhtMs <= SENSOR_STALE_MS) {
    object_t temperatureValue, temperatureUnit, temperatureTime, temperatureData, temperatureNode;
    writer.create(temperatureValue, "value", number_t(currentTemperatureC, 1));
    writer.create(temperatureUnit, "unit", string_t("C"));
    writer.join(temperatureData, 2, temperatureValue, temperatureUnit);
    writer.create(temperatureTime, "timestamp", timestamp);
    writer.join(temperatureNode, 2, temperatureData, temperatureTime);
    writer.create(sensors, "temperature", temperatureNode);

    object_t humidityValue, humidityUnit, humidityTime, humidityData, humidityNode;
    writer.create(humidityValue, "value", number_t(currentHumidity, 1));
    writer.create(humidityUnit, "unit", string_t("%"));
    writer.join(humidityData, 2, humidityValue, humidityUnit);
    writer.create(humidityTime, "timestamp", timestamp);
    writer.join(humidityNode, 2, humidityData, humidityTime);
    writer.create(sensors, "humidity", humidityNode);
    hasReading = true;
  }
  if (SENSOR_FLAME_ENABLED) {
    object_t detected, timeNode, node;
    writer.create(detected, "detected", currentFlameDetected);
    writer.create(timeNode, "timestamp", timestamp);
    writer.join(node, 2, detected, timeNode);
    writer.create(sensors, "flame", node);
    hasReading = true;
  }
  if (!hasReading) {
    Serial.println("No enabled sensor has a valid reading to upload.");
    return false;
  }

  const bool ok = database.set<object_t>(firebase_client, devicePath("sensors"), sensors);
  if (!ok) logFirebaseError("write sensors");
  else Serial.printf("Telemetry publish completed: /devices/%s/sensors (Unix ms timestamp=%llu).\n",
    DEVICE_ID, static_cast<unsigned long long>(timestamp));
  return ok;
}

void republishActualActuators() {
  JsonWriter writer;
  object_t payload;
  writer.create(payload, "valve", string_t(actuators.valveOpen ? "OPEN" : "CLOSED"));
  writer.create(payload, "powerCut", string_t(actuators.powerOn ? "ON" : "OFF"));
  writer.create(payload, "fan", string_t(actuators.fanOn ? "ON" : "OFF"));
  writer.create(payload, "buzzer", string_t(actuators.buzzerOn ? "ON" : "OFF"));
  writer.create(payload, "extinguisher", string_t(actuators.extinguisherOn ? "ON" : "OFF"));
  const uint64_t timestamp = epochMilliseconds();
  if (timestamp > 0) writer.create(payload, "updatedAt", timestamp);
  const bool ok = database.update<object_t>(firebase_client, devicePath("actuators"), payload);
  if (!ok) logFirebaseError("sync actual actuator state");
  else {
    actuatorsPathNeedsRepublish = false;
    Serial.printf(
      "Actuator state publish completed: valve=%s powerCut=%s fan=%s buzzer=%s extinguisher=%s.\n",
      actuators.valveOpen ? "OPEN" : "CLOSED",
      actuators.powerOn ? "ON" : "OFF",
      actuators.fanOn ? "ON" : "OFF",
      actuators.buzzerOn ? "ON" : "OFF",
      actuators.extinguisherOn ? "ON" : "OFF");
  }
}

void applyCloudActuatorState(const JsonDocument &doc) {
  const String valve = doc["valve"] | "";
  const String power = doc["powerCut"] | "";
  const String fan = doc["fan"] | "";
  const String buzzer = doc["buzzer"] | "";
  const String extinguisher = doc["extinguisher"] | "";

  bool changed = false;
  bool valveRejected = false;
  if (valve == "OPEN" && !actuators.valveOpen) {
    if (sensorsReadyForGasOpen()) actuators.valveOpen = true;
    else {
      valveRejected = true;
      actuatorsPathNeedsRepublish = true;
      Serial.println("Actuator command REJECTED: valve=OPEN blocked by warmup, stale/missing sensor, hazard, or emergency interlock.");
    }
    changed = actuators.valveOpen;
  }
  else if (valve == "CLOSED" && actuators.valveOpen) { actuators.valveOpen = false; changed = true; }
  if (power == "ON" && !actuators.powerOn) { actuators.powerOn = true; changed = true; }
  else if (power == "OFF" && actuators.powerOn) { actuators.powerOn = false; changed = true; }
  if (fan == "ON" && !actuators.fanOn) { actuators.fanOn = true; changed = true; }
  else if (fan == "OFF" && actuators.fanOn) { actuators.fanOn = false; changed = true; }
  if (buzzer == "ON" && !actuators.buzzerOn) { actuators.buzzerOn = true; changed = true; }
  else if (buzzer == "OFF" && actuators.buzzerOn) { actuators.buzzerOn = false; changed = true; }
  if (extinguisher == "ON" && !actuators.extinguisherOn) { actuators.extinguisherOn = true; changed = true; }
  else if (extinguisher == "OFF" && actuators.extinguisherOn) { actuators.extinguisherOn = false; changed = true; }

  if (changed) {
    applySafetyInterlocks();
    writeActuatorsToPins();
    Serial.println("Actuator output pin update completed.");
    Serial.printf("Actuator command applied from /devices/%s/actuators: valve=%s powerCut=%s fan=%s buzzer=%s extinguisher=%s.\n",
      DEVICE_ID, actuators.valveOpen ? "OPEN" : "CLOSED",
      actuators.powerOn ? "ON" : "OFF", actuators.fanOn ? "ON" : "OFF",
      actuators.buzzerOn ? "ON" : "OFF",
      actuators.extinguisherOn ? "ON" : "OFF");
  }
  if (actuatorsPathNeedsRepublish) {
    if (!valveRejected) Serial.println("Actuator state differs from requested state; publishing actual ESP32 outputs.");
    republishActualActuators();
  }
}

void pollActuatorsAndSafety() {
  const String actuatorJson = database.get<String>(firebase_client, devicePath("actuators"));
  if (firebase_client.lastError().code() != 0) {
    logFirebaseError("read actuators");
    return;
  }
  if (actuatorJson.length() > 0 && actuatorJson != "null") {
    JsonDocument doc;
    if (deserializeJson(doc, actuatorJson)) {
      Serial.println("Could not parse actuator object from Realtime Database.");
    } else {
      Serial.printf(
        "Actuator instructions fetched from /devices/%s/actuators: valve=%s powerCut=%s fan=%s buzzer=%s extinguisher=%s.\n",
        DEVICE_ID,
        doc["valve"] | "(missing)", doc["powerCut"] | "(missing)",
        doc["fan"] | "(missing)", doc["buzzer"] | "(missing)",
        doc["extinguisher"] | "(missing)");
      applyCloudActuatorState(doc);
    }
  } else {
    Serial.println("Actuator fetch completed: no cloud state exists yet; current outputs are unchanged.");
  }
}

void setup() {
  Serial.begin(115200);
  delay(100);
  Serial.println("Starting SanketSeva ESP32. Serial output does not print stored passwords.");
  bootMs = millis();

  initializeSafeOutputs();
  Serial.println("Safe relay outputs initialized: valve, powerCut, fan, buzzer, and extinguisher are OFF.");
  pinMode(PIN_FLAME_DIGITAL, INPUT_PULLUP);
  analogReadResolution(12);
  analogSetPinAttenuation(PIN_MQ6_GAS_ADC, ADC_11db);
  analogSetPinAttenuation(PIN_MQ2_SMOKE_ADC, ADC_11db);
  dht.begin();
  Serial.println("Sensor drivers initialized.");

  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  Serial.printf("Wi-Fi connection requested for SSID: %s\n", WIFI_SSID);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  configTime(0, 0, "pool.ntp.org", "time.google.com");

  // Replace setInsecure() with a trusted CA certificate for production use.
  // This keeps the example easy to bring up but does not validate server identity.
  ssl_client.setInsecure();
  ssl_client.setConnectionTimeout(10000);
  ssl_client.setHandshakeTimeout(15);

  Serial.println("Firebase authentication initialization started.");
  initializeApp(firebase_client, firebase_app, getAuth(user_auth), 120000);
  firebase_app.getApp<RealtimeDatabase>(database);
  database.url(FIREBASE_DATABASE_URL);
  Serial.println("SanketSeva ESP32 setup completed. Valve and GPIO17 light relay are held OFF until commanded.");
}

void loop() {
  firebase_app.loop();
  connectWiFi();

  const uint32_t now = millis();
  if (now - lastSensorSampleMs >= SENSOR_SAMPLE_MS) {
    lastSensorSampleMs = now;
    sampleSensors();
    applySafetyInterlocks();
  }

  if (!firebaseReady()) return;

  if (lastSensorSampleMs != 0 && lastTelemetryAttemptSampleMs != lastSensorSampleMs) {
    lastTelemetryAttemptSampleMs = lastSensorSampleMs;
    publishSensorTelemetry();
  }

  if (now - lastCommandPollMs >= COMMAND_POLL_MS) {
    lastCommandPollMs = now;
    pollActuatorsAndSafety();
  }
  if (now - lastSafetySettingsPollMs >= SAFETY_SETTINGS_POLL_MS) {
    lastSafetySettingsPollMs = now;
    loadSafetySettings();
    applySafetyInterlocks();
  }
}
