// ==================== INCLUDES ====================
#include <WiFi.h>
#include <AsyncTCP.h>
#include <ESPAsyncWebServer.h>
#include <ArduinoJson.h>
#include <EEPROM.h>
#include <TinyGPS++.h>
#include <HardwareSerial.h>
#include <Wire.h>
#include <hd44780.h>
#include <hd44780ioClass/hd44780_I2Cexp.h>

// Include enhanced headers
#include "Config.h"
#include "MotorControl.h"
#include "KalmanFilter.h"
#include "Calibration.h"
#include "SystemState.h"
#include "FuzzyPID.h"
#include "Enhanced_WebInterface.h"

// ==================== GLOBAL VARIABLE DEFINITIONS ====================
// Define variables that are declared extern in headers
void resetKalmanFilter(KalmanState &kalman);
bool verboseMode = false;
CropType currentCrop = CROP_WHEAT;
float customSpacing = 0.20f;
bool cropConfigChanged = false;
bool gpsJustConnected = false;
bool gpsStabilized = false; 
unsigned long gpsConnectionTime = 0;
int lastSatelliteCount = 0;
unsigned long lastGpsStabilizationCheck = 0;
// ==================== SHARED VARIABLES WITH MUTEX PROTECTION ====================
SemaphoreHandle_t systemStateMutex = NULL;

// Thread-safe state structure
struct SafeSystemState {
  bool testMode;
  float testSpeedKmh;
  bool testSpeedSet;
  bool emergencyStop;
  bool fuzzyControlEnabled;
  CropType currentCrop;
  float customSpacing;
} safeState = {false, 0.0f, false, false, true, CROP_WHEAT, 0.15f};

// Thread-safe getters and setters
bool getTestMode() {
  bool result = false;
  if (xSemaphoreTake(systemStateMutex, 10)) {
    result = safeState.testMode;
    xSemaphoreGive(systemStateMutex);
  }
  return result;
}

void setTestMode(bool value) {
  if (xSemaphoreTake(systemStateMutex, 10)) {
    safeState.testMode = value;
    testMode = value; // Update global for compatibility
    xSemaphoreGive(systemStateMutex);
    Serial.printf("[SYNC] Test mode set to: %s\n", value ? "TRUE" : "FALSE");
  }
}

bool getTestSpeedSet() {
  bool result = false;
  if (xSemaphoreTake(systemStateMutex, 10)) {
    result = safeState.testSpeedSet;
    xSemaphoreGive(systemStateMutex);
  }
  return result;
}

void setTestSpeed(float speed, bool isSet) {
  if (xSemaphoreTake(systemStateMutex, 10)) {
    safeState.testSpeedKmh = speed;
    safeState.testSpeedSet = isSet;
    testSpeedKmh = speed; // Update global for compatibility
    testSpeedSet = isSet;
    xSemaphoreGive(systemStateMutex);
    Serial.printf("[SYNC] Test speed set: %.1f km/h, isSet: %s\n",
                  speed, isSet ? "TRUE" : "FALSE");
  }
}

bool getEmergencyStop() {
  bool result = false;
  if (xSemaphoreTake(systemStateMutex, 10)) {
    result = safeState.emergencyStop;
    xSemaphoreGive(systemStateMutex);
  }
  return result;
}

void setEmergencyStop(bool value) {
  if (xSemaphoreTake(systemStateMutex, 10)) {
    safeState.emergencyStop = value;
    emergencyStop = value; // Update global for compatibility
    xSemaphoreGive(systemStateMutex);
    Serial.printf("[SYNC] Emergency stop set to: %s\n", value ? "TRUE" : "FALSE");
  }
}

void setCropType(CropType crop) {
  if (xSemaphoreTake(systemStateMutex, 10)) {
    safeState.currentCrop = crop;
    currentCrop = crop; // Update global variable
    xSemaphoreGive(systemStateMutex);
    Serial.printf("[SYNC] Crop type set to: %s\n", cropConfigs[crop].name);
  }
}

// ==================== GLOBAL OBJECTS ====================
TinyGPSPlus gps;
HardwareSerial gpsSerial(2);
hd44780_I2Cexp lcd(0x27);
KalmanState kalman;
EEPROMData eepromData;
AsyncWebServer server(80);
DetailedStats detailedStats;

// ==================== SYSTEM STATE ====================
extern ControlState controlState;
extern bool emergencyStop;
extern float calib_a;
extern float calib_b;
extern bool calibrated;

// Enhanced state variables
bool awaitingSpeed = false;
bool systemReady = false;
bool autoMode = false;
bool fuzzyControlEnabled = true;
volatile unsigned long seedsDroppedCount = 0;

// System logs array
String systemLogs[50];
int logIndex = 0;

// WiFi AP Configuration
const char* ap_ssid = "SeedDrill";
const char* ap_password = "12345678";

// Timing variables
unsigned long lastDisplayUpdate = 0;
unsigned long lastStatusPrint = 0;
unsigned long lastSystemCheck = 0;
unsigned long lastEnvironmentalUpdate = 0;
unsigned long lastTestModeMonitor = 0;

// Task handles for dual-core operation
TaskHandle_t taskGPSHandle = NULL;
TaskHandle_t taskMotorHandle = NULL;

// ==================== SYSTEM LOG FUNCTION ====================
void addSystemLog(String message, String level = "INFO") {
  if (logIndex >= 50) {
    // Circular buffer - overwrite oldest logs
    logIndex = 0;
  }
  
  String timestamp = String(millis() / 1000);
  systemLogs[logIndex] = "[" + timestamp + "] " + level + ": " + message;
  logIndex++;
  
  // Always print web-related logs, or if verbose mode is on
  if (verboseMode || message.indexOf("web") >= 0 || message.indexOf("Web") >= 0 || 
      message.indexOf("WEB") >= 0 || level == "ERROR" || level == "WARNING") {
    Serial.println("[LOG] " + message);
  }
  
  // Update statistics for errors
  if (level == "ERROR") {
    detailedStats.lastError = message;
    detailedStats.systemHealth = "Warning";
  }
}

// ==================== ENHANCED WEB SERVER SETUP ====================
void setupEnhancedWebServer() {
  // Create mutex for thread safety
  systemStateMutex = xSemaphoreCreateMutex();
  
  // Add CORS headers to all responses
  DefaultHeaders::Instance().addHeader("Access-Control-Allow-Origin", "*");
  DefaultHeaders::Instance().addHeader("Access-Control-Allow-Methods", "GET,POST,DELETE,OPTIONS");
  DefaultHeaders::Instance().addHeader("Access-Control-Allow-Headers", "Content-Type");

  // Serve main multi-crop interface
  server.on("/", HTTP_GET, [](AsyncWebServerRequest *request) {
    Serial.println(F("[WEB] Multi-crop interface requested"));
    request->send_P(200, "text/html", MULTICROP_HTML);
  });

  // FIXED: Crop selection endpoint with proper body handling
  server.on("/select-crop", HTTP_POST, [](AsyncWebServerRequest *request) {
    Serial.println("[DEBUG] Crop selection endpoint called");
  }, NULL, [](AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total) {
    // Handle body data properly
    String body = "";
    for (size_t i = 0; i < len; i++) {
      body += (char)data[i];
    }
    
    Serial.println("[DEBUG] Received crop body data: " + body);
    
    DynamicJsonDocument doc(512);
    DeserializationError error = deserializeJson(doc, body);
    
    if (error) {
      Serial.println("[ERROR] Crop JSON parsing failed: " + String(error.c_str()));
      request->send(400, "application/json", "{\"success\":false,\"error\":\"Invalid JSON\"}");
      return;
    }
    
    if (!doc.containsKey("cropId")) {
      Serial.println("[ERROR] Missing cropId in request");
      request->send(400, "application/json", "{\"success\":false,\"error\":\"Missing cropId\"}");
      return;
    }
    
    String cropId = doc["cropId"];
    Serial.println("[DEBUG] Crop ID received: " + cropId);
    
    // Find and set crop
    bool cropFound = false;
    for (int i = 0; i < CROP_COUNT; i++) {
      if (strcmp(cropConfigs[i].name, cropId.c_str()) == 0) {
        setCropType((CropType)i);
        customSpacing = cropConfigs[i].targetSpacing;
        cropConfigChanged = true;
        Serial.printf("[WEB] Crop selected: %s\n", cropConfigs[i].name);
        addSystemLog("Crop selected via web: " + String(cropConfigs[i].name));
        
        String response = "{\"success\":true,\"crop\":\"" + String(cropConfigs[i].name) + 
                         "\",\"spacing\":" + String(customSpacing * 100) + "}";
        request->send(200, "application/json", response);
        cropFound = true;
        break;
      }
    }
    
    if (!cropFound) {
      Serial.println("[ERROR] Crop not found: " + cropId);
      request->send(400, "application/json", "{\"success\":false,\"error\":\"Crop not found\"}");
    }
  });

  // FIXED: Test mode endpoint with proper body handling
  server.on("/test_mode", HTTP_POST, [](AsyncWebServerRequest *request) {
    Serial.println("[DEBUG] Test mode endpoint called");
  }, NULL, [](AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total) {
    // Handle POST body data properly
    String body = "";
    for (size_t i = 0; i < len; i++) {
      body += (char)data[i];
    }
    
    Serial.println("[DEBUG] Test mode body received: " + body);
    
    if (body.length() == 0) {
      Serial.println("[ERROR] Empty body received");
      request->send(400, "application/json", "{\"success\":false,\"error\":\"No body data\"}");
      return;
    }
    
    DynamicJsonDocument doc(512);
    DeserializationError error = deserializeJson(doc, body);
    
    if (error) {
      Serial.println("[ERROR] JSON parsing failed: " + String(error.c_str()));
      request->send(400, "application/json", "{\"success\":false,\"error\":\"Invalid JSON: " + String(error.c_str()) + "\"}");
      return;
    }
    
    // Validate required fields
    if (!doc.containsKey("speed")) {
      Serial.println("[ERROR] Missing speed parameter");
      request->send(400, "application/json", "{\"success\":false,\"error\":\"Missing speed parameter\"}");
      return;
    }
    
    float speed = doc["speed"];
    int duration = doc.containsKey("duration") ? (int)doc["duration"] : 60; // Default 60 seconds
    String crop = doc.containsKey("crop") ? doc["crop"].as<String>() : "current";
    
    Serial.printf("[DEBUG] Parsed values - Speed: %.1f, Duration: %d, Crop: %s\n", speed, duration, crop.c_str());
    
    // Validate speed range
    if (speed < 1.0f || speed > 15.0f) {
      Serial.printf("[ERROR] Invalid speed range: %.1f\n", speed);
      request->send(400, "application/json", "{\"success\":false,\"error\":\"Speed must be between 1.0 and 15.0 km/h\"}");
      return;
    }
    
    // Apply test mode settings
    setTestSpeed(speed, true);
    setTestMode(true);
    setEmergencyStop(false);
    
    Serial.printf("[WEB] Test mode started: %.1f km/h for %d seconds\n", speed, duration);
    addSystemLog("Test mode started via web: " + String(speed) + " km/h");
    
    // Send success response
    String response = "{\"success\":true,\"message\":\"Test mode started at " + String(speed) + " km/h\"}";
    request->send(200, "application/json", response);
  });

  // Test mode stop endpoint
  server.on("/test_mode", HTTP_DELETE, [](AsyncWebServerRequest *request) {
    setTestMode(false);
    setTestSpeed(0.0f, false);
    stopMotor();
    Serial.println("[WEB] Test mode stopped via web interface");
    addSystemLog("Test mode stopped via web interface");
    request->send(200, "application/json", "{\"success\":true,\"message\":\"Test mode stopped\"}");
  });

  // FIXED: Enhanced crop configuration endpoint with proper body handling
  server.on("/apply-config", HTTP_POST, [](AsyncWebServerRequest *request) {
    Serial.println("[DEBUG] Apply config endpoint called");
  }, NULL, [](AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total) {
    String body = "";
    for (size_t i = 0; i < len; i++) {
      body += (char)data[i];
    }
    
    Serial.println("[DEBUG] Config body received: " + body);
    
    DynamicJsonDocument doc(1024);
    if (deserializeJson(doc, body) == DeserializationError::Ok) {
      String cropId = doc["crop"];
      float spacing = doc["spacing"];
      float seedRate = doc["seedRate"];
      float speed = doc["speed"];
      String soilType = doc["soilType"];
      String season = doc["season"];

      // Apply crop configuration
      for (int i = 0; i < CROP_COUNT; i++) {
        if (strcmp(cropConfigs[i].name, cropId.c_str()) == 0) {
          setCropType((CropType)i);
          customSpacing = spacing / 100.0f; // Convert cm to m
          cropConfigChanged = true;
          break;
        }
      }

      // Configure fuzzy controller for crop and soil
      fuzzyController.configure_for_crop_type(currentCrop);
      if (soilType == "clay") fuzzyController.configure_for_soil_type(SOIL_CLAY);
      else if (soilType == "sandy") fuzzyController.configure_for_soil_type(SOIL_SANDY);
      else if (soilType == "black-cotton") fuzzyController.configure_for_soil_type(SOIL_BLACK_COTTON);
      else if (soilType == "alluvial") fuzzyController.configure_for_soil_type(SOIL_ALLUVIAL);
      else if (soilType == "red-laterite") fuzzyController.configure_for_soil_type(SOIL_RED_LATERITE);
      else fuzzyController.configure_for_soil_type(SOIL_LOAMY);

      // Configure for season
      if (season == "kharif") fuzzyController.configure_for_season(SEASON_KHARIF);
      else if (season == "rabi") fuzzyController.configure_for_season(SEASON_RABI);
      else if (season == "zaid") fuzzyController.configure_for_season(SEASON_ZAID);

      addSystemLog("Crop configured: " + String(cropConfigs[currentCrop].name) +
                   ", Spacing: " + String(spacing) + "cm");

      String response = "Configuration Applied:\n";
      response += "Crop: " + String(cropConfigs[currentCrop].name) + "\n";
      response += "Spacing: " + String(spacing) + "cm\n";
      response += "Seed Rate: " + String(seedRate) + " kg/ha\n";
      response += "Soil: " + soilType + "\n";
      response += "Season: " + season;

      request->send(200, "text/plain", response);
    } else {
      request->send(400, "text/plain", "Invalid JSON data");
    }
  });

  // Enhanced system status endpoint with more complete data
  server.on("/status", HTTP_GET, [](AsyncWebServerRequest *request) {
    DynamicJsonDocument doc(1024);
    doc["motor_running"] = controlState.motorRunning;
    doc["gps_locked"] = controlState.gpsLocked;
    doc["satellites"] = controlState.satelliteCount;
    doc["system_ready"] = systemReady;
    doc["current_crop"] = cropConfigs[currentCrop].name;
    doc["crop_hindi"] = cropConfigs[currentCrop].name;
    doc["target_spacing"] = customSpacing * 100;
    doc["speed"] = controlState.rawSpeedKmh;
    doc["rpm"] = (int)controlState.targetRPM;
    doc["pwm"] = getCurrentPWM();
    doc["field_efficiency"] = detailedStats.fieldEfficiency;
    doc["area_covered"] = detailedStats.totalDistance * 0.1;
    doc["fuzzy_active"] = fuzzyControlEnabled;
    doc["soil_moisture"] = controlState.soilMoisture;
    doc["motor_temp"] = controlState.motorTemp;
    doc["test_mode"] = getTestMode();
    doc["test_speed"] = safeState.testSpeedKmh;
    doc["emergency_stop"] = getEmergencyStop();
    doc["hdop"] = controlState.gpsHDOP;
    doc["uptime"] = millis() / 1000;
    doc["free_heap"] = ESP.getFreeHeap();

    String jsonString;
    serializeJson(doc, jsonString);
    request->send(200, "application/json", jsonString);
  });

  // NEW: Get available crops endpoint
  server.on("/crops", HTTP_GET, [](AsyncWebServerRequest *request) {
    DynamicJsonDocument doc(2048);
    JsonArray cropsArray = doc.createNestedArray("crops");
    
    for (int i = 0; i < CROP_COUNT; i++) {
      JsonObject crop = cropsArray.createNestedObject();
      crop["id"] = cropConfigs[i].name;
      crop["name"] = cropConfigs[i].name;
      crop["hindi"] = cropConfigs[i].name;
      crop["spacing"] = (int)(cropConfigs[i].targetSpacing * 100);
      crop["rate"] = cropConfigs[i].seedRate;
      crop["yield"] = cropConfigs[i].expectedYield;
      crop["season"] = "Kharif/Rabi";
    }
    
    String jsonString;
    serializeJson(doc, jsonString);
    request->send(200, "application/json", jsonString);
  });

  // Emergency stop endpoint
  server.on("/emergency", HTTP_POST, [](AsyncWebServerRequest *request) {
    setEmergencyStop(true);
    setTestMode(false);
    setTestSpeed(0.0f, false);
    autoMode = false;
    stopMotor();
    Serial.println("[WEB] Emergency stop activated via web interface");
    addSystemLog("Emergency stop activated via web interface", "WARNING");
    request->send(200, "text/plain", "Emergency Stop Activated");
  });

  // Calibration endpoint
  server.on("/calibrate", HTTP_POST, [](AsyncWebServerRequest *request) {
    addSystemLog("Motor calibration initiated via web interface");
    request->send(200, "text/plain", "Calibration started - check serial monitor for progress");
    // Perform calibration in background task
    xTaskCreate([](void*) {
      performEnhancedCalibration();
      vTaskDelete(NULL);
    }, "CalibrationTask", 8192, NULL, 1, NULL);
  });

  // Diagnostics endpoint
  server.on("/diagnostics", HTTP_GET, [](AsyncWebServerRequest *request) {
    String diagnostics = "System Diagnostics:\n";
    diagnostics += "Free Heap: " + String(ESP.getFreeHeap()) + " bytes\n";
    diagnostics += "Uptime: " + String(millis() / 1000) + " seconds\n";
    diagnostics += "GPS Status: " + String(controlState.gpsLocked ? "LOCKED" : "SEARCHING") + "\n";
    diagnostics += "Motor Status: " + String(controlState.motorRunning ? "RUNNING" : "STOPPED") + "\n";
    diagnostics += "Calibration: " + String(calibrated ? "DONE" : "NEEDED") + "\n";
    diagnostics += "Current Crop: " + String(cropConfigs[currentCrop].name) + "\n";
    diagnostics += "Test Mode: " + String(getTestMode() ? "ACTIVE" : "INACTIVE") + "\n";
    diagnostics += "Emergency Stop: " + String(getEmergencyStop() ? "ACTIVE" : "INACTIVE") + "\n";
    request->send(200, "text/plain", diagnostics);
  });

  // Factory reset endpoint
  server.on("/factory_reset", HTTP_POST, [](AsyncWebServerRequest *request) {
    addSystemLog("Factory reset initiated via web interface", "WARNING");
    // Reset all settings
    setTestMode(false);
    setTestSpeed(0.0f, false);
    setEmergencyStop(false);
    currentCrop = CROP_WHEAT;
    customSpacing = 0.20f;
    fuzzyControlEnabled = true;
    
    // Clear EEPROM
    for (int i = 0; i < EEPROM_SIZE; i++) {
      EEPROM.write(i, 0);
    }
    EEPROM.commit();
    
    request->send(200, "text/plain", "Factory reset completed");
    // Restart ESP32 after a delay
    delay(1000);
    ESP.restart();
  });

  // Handle OPTIONS requests for CORS
  server.onNotFound([](AsyncWebServerRequest *request) {
    if (request->method() == HTTP_OPTIONS) {
      request->send(200);
    } else {
      request->send(404, "text/plain", "Not Found");
    }
  });

  server.begin();
  Serial.println(F("[WEB] Enhanced thread-safe web server started"));
}

// ==================== ENHANCED TEST MODE MONITORING ====================
void printSimpleFieldStatus() {
    static unsigned long lastSimplePrint = 0;
    if (millis() - lastSimplePrint < 500) return;
    lastSimplePrint = millis();

    if (testMode && testSpeedSet) {
        Serial.printf("TEST | Speed: %.1f km/h | Target RPM: %.0f | PWM: %d | %s\n",
                      testSpeedKmh, controlState.targetRPM, getCurrentPWM(),
                      controlState.motorRunning ? "RUN" : "STOP");
    } else {
        String gpsStatus = "";
        if (!controlState.gpsLocked) {
            gpsStatus = "SEARCH";
        } else if (gpsJustConnected && !gpsStabilized) {
            gpsStatus = "STAB";
        } else {
            gpsStatus = "OK";
        }
        
        Serial.printf("GPS | Raw: %.1f | Filtered: %.1f km/h | Sat: %d | HDOP: %.1f | RPM: %.0f | PWM: %d | %s\n",
                      controlState.rawSpeedKmh,
                      controlState.filteredSpeed * 3.6f,
                      controlState.satelliteCount,
                      controlState.gpsHDOP,
                      controlState.targetRPM,
                      getCurrentPWM(),
                      gpsStatus.c_str());
    }
}

// ==================== REPLACE EXISTING VERBOSE FUNCTIONS ====================
void printTestModeStatus() {
  if (!testMode || !testSpeedSet) return;

  // Only print if verbose mode is enabled
  if (verboseMode) {
    static unsigned long lastTestPrint = 0;
    if (millis() - lastTestPrint < 2000) return;
    lastTestPrint = millis();

    Serial.printf("[TEST] Speed: %.1f km/h | RPM: %.0f/%.0f | PWM: %d | %s\n",
                  testSpeedKmh,
                  controlState.targetRPM,
                  controlState.actualRPM,
                  getCurrentPWM(),
                  controlState.motorRunning ? "RUN" : "STOP"
                 );
  }
}

void updateMotorControl() {
    // Don't run motor if GPS just connected and isn't stable yet
    if (gpsJustConnected && !gpsStabilized) {
        stopMotor();
        controlState.motorRunning = false;
        controlState.targetRPM = 0;
        return;
    }

    if (controlState.speedValid && controlState.filteredSpeed > 0.1f) {
        float targetRPM = calculateTargetRPM(controlState.filteredSpeed);
        controlState.targetRPM = targetRPM;
        int pwm = calculateAdvancedPWM(targetRPM, true);
        if (pwm > 0 && !emergencyStop) {
            setEnhancedMotorForward(pwm);
            controlState.motorRunning = true;
        } else {
            stopMotor();
            controlState.motorRunning = false;
        }
    } else {
        controlState.targetRPM = 0;
        stopMotor();
        controlState.motorRunning = false;
    }
}

// ==================== SIMPLIFIED SYSTEM HEARTBEAT ====================
void printSimpleHeartbeat() {
  static unsigned long lastHeartbeat = 0;
  if (verboseMode && (millis() - lastHeartbeat > 30000)) {
    Serial.printf("[SYS] %s | %s | %.1fh uptime\n",
                  systemReady ? "READY" : "WAIT",
                  cropConfigs[currentCrop].name,
                  millis() / 3600000.0f
                 );
    lastHeartbeat = millis();
  }
}

// ==================== ENHANCED SERIAL COMMANDS ====================
void handleEnhancedSerialCommands() {
  if (!Serial.available()) return;

  String line = Serial.readStringUntil('\n');
  line.trim();
  line.toLowerCase();

  // Toggle verbose mode
  if (line == "verbose" || line == "v") {
    verboseMode = !verboseMode;
    Serial.printf("Output mode: %s\n", verboseMode ? "VERBOSE" : "FIELD");
    return;
  }

  // Test mode commands (use thread-safe functions)
  if (line == "t" || line == "test") {
    bool currentTestMode = getTestMode();
    if (currentTestMode) {
      setTestMode(false);
      setTestSpeed(0.0f, false);
      stopMotor();
      Serial.println("Test mode OFF");
      addSystemLog("Test mode deactivated");
    } else {
      Serial.println("Test mode ON. Enter speed (1-15 km/h):");
      awaitingSpeed = true;
    }
    return;
  }

  if (awaitingSpeed) {
    float speed = line.toFloat();
    if (speed >= 1.0f && speed <= 15.0f) {
      setTestSpeed(speed, true);
      setTestMode(true);
      awaitingSpeed = false;
      Serial.printf("Test speed: %.1f km/h\n", speed);
      addSystemLog("Test speed set: " + String(speed) + " km/h");
    } else {
      Serial.println("Enter 1-15 km/h:");
    }
    return;
  }

  if (line == "help" || line == "h") {
    Serial.println("Commands:");
    Serial.println("t, test - Toggle test mode");
    Serial.println("crops - List crops");
    Serial.println("crop - Select crop");
    Serial.println("v, verbose - Toggle output mode");
    Serial.println("fuzzy - Toggle fuzzy control");
    Serial.println("c, calib - Calibrate motor");
    Serial.println("s, status - Show system status");
    return;
  }

  // Crop selection command
  if (line.startsWith("crop ")) {
    String cropName = line.substring(5);
    cropName.trim();
    for (int i = 0; i < CROP_COUNT; i++) {
      if (strcmp(cropConfigs[i].name, cropName.c_str()) == 0) {
        setCropType((CropType)i);
        customSpacing = cropConfigs[i].targetSpacing;
        Serial.printf("Crop selected: %s\n", cropConfigs[i].name);
        addSystemLog("Crop selected: " + String(cropConfigs[i].name));
        return;
      }
    }
    Serial.println("Crop not found. Available crops:");
    for (int i = 0; i < CROP_COUNT; i++) {
      Serial.printf(" %s\n", cropConfigs[i].name);
    }
    return;
  }

  if (line == "crops") {
    Serial.println("Available crops:");
    for (int i = 0; i < CROP_COUNT; i++) {
      Serial.printf(" %d: %s (%.1fcm spacing)\n",
                    i, cropConfigs[i].name, cropConfigs[i].targetSpacing * 100);
    }
    return;
  }

  // Other existing commands
  if (line == "c" || line == "calib") {
    performEnhancedCalibration();
  } else if (line == "s" || line == "status") {
    printDetailedStatus();
  } else if (line == "fuzzy") {
    fuzzyControlEnabled = !fuzzyControlEnabled;
    Serial.printf("Fuzzy control: %s\n", fuzzyControlEnabled ? "ENABLED" : "DISABLED");
    addSystemLog("Fuzzy control toggled: " + String(fuzzyControlEnabled ? "ON" : "OFF"));
  }
}

// ==================== DETAILED STATUS (ONLY WHEN REQUESTED) ====================
void printDetailedStatus() {
  Serial.println("\n==================== SYSTEM STATUS ====================");
  Serial.printf("Crop: %s (%.1fcm spacing)\n",
                cropConfigs[currentCrop].name, customSpacing * 100);

  if (testMode && testSpeedSet) {
    Serial.println("Mode: TEST");
    Serial.printf("Test Speed: %.1f km/h\n", testSpeedKmh);
    Serial.printf("Target RPM: %.0f\n", controlState.targetRPM);
    Serial.printf("PWM: %d\n", getCurrentPWM());
    Serial.printf("Motor: %s\n", controlState.motorRunning ? "RUNNING" : "STOPPED");
  } else {
    Serial.println("Mode: GPS");
    Serial.printf("Raw Speed: %.1f km/h\n", controlState.rawSpeedKmh);
    Serial.printf("Filtered Speed: %.1f km/h\n", controlState.filteredSpeed * 3.6f);
    Serial.printf("GPS: %s (%d satellites, HDOP: %.1f)\n",
                  controlState.gpsLocked ? "LOCKED" : "SEARCHING",
                  controlState.satelliteCount, controlState.gpsHDOP);
    Serial.printf("Target RPM: %.0f\n", controlState.targetRPM);
    Serial.printf("PWM: %d\n", getCurrentPWM());
  }

  Serial.printf("System: %s\n", systemReady ? "READY" : "STANDBY");
  Serial.printf("Free Memory: %d KB\n", ESP.getFreeHeap() / 1024);
  Serial.printf("Fuzzy Control: %s\n", fuzzyControlEnabled ? "ENABLED" : "DISABLED");
  Serial.printf("Emergency Stop: %s\n", getEmergencyStop() ? "ACTIVE" : "INACTIVE");
  Serial.println("====================\n");
}

// ==================== FIXED LCD INITIALIZATION ====================
void initializeEnhancedLCD() {
  Wire.begin(LCD_SDA, LCD_SCL);
  Wire.setClock(100000);
  int status = lcd.begin(20, 4);
  if (status != 0) {
    Serial.println(F("[ERROR] LCD initialization failed"));
    Serial.printf("[ERROR] LCD status code: %d\n", status);
    addSystemLog("LCD initialization failed", "ERROR");
    return;
  }

  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print(F("Multi-Crop Drill"));
  lcd.setCursor(0, 1);
  lcd.print(F("System Starting..."));
  Serial.println(F("[LCD] Enhanced 20x4 LCD successfully initialized"));
  addSystemLog("Enhanced 20x4 LCD with multi-crop support initialized");
}

void initializeEnhancedWiFi() {
  WiFi.mode(WIFI_AP);
  WiFi.softAPConfig(
    IPAddress(192, 168, 4, 1),
    IPAddress(192, 168, 4, 1),
    IPAddress(255, 255, 255, 0)
  );

  if (WiFi.softAP(ap_ssid, ap_password, 6, 0, 8)) {
    Serial.printf("[WIFI] Enhanced AP Started: %s\n", ap_ssid);
    Serial.printf("[WIFI] Password: %s\n", ap_password);
    Serial.printf("[WIFI] IP Address: %s\n", WiFi.softAPIP().toString().c_str());
    Serial.println(F("[WIFI] Connect to access web interface"));
    setupEnhancedWebServer();
    addSystemLog("Enhanced WiFi AP started successfully");
  } else {
    Serial.println(F("[WIFI] Failed to start enhanced WiFi AP"));
    addSystemLog("Enhanced WiFi AP failed to start", "ERROR");
  }
}

// ==================== ARDUINO SETUP FUNCTION ====================
void setup() {
  Serial.begin(115200);
  Serial.println(F("\n==================== MULTI-CROP SEED DRILL PRO ===================="));
  Serial.println(F("Enhanced Agriculture System with AI-Driven Control"));
  Serial.println(F("================================================================="));

  EEPROM.begin(EEPROM_SIZE);
  Serial.println(F("[INIT] EEPROM initialized"));

  systemStateMutex = xSemaphoreCreateMutex();
  if (systemStateMutex == NULL) {
    Serial.println(F("[ERROR] Failed to create system mutex"));
    addSystemLog("Failed to create system mutex", "ERROR");
  } else {
    Serial.println(F("[INIT] System mutex created"));
  }

  initializeEnhancedLCD();

  gpsSerial.begin(9600, SERIAL_8N1, GPS_RX_PIN, GPS_TX_PIN);
  Serial.println(F("[INIT] GPS serial initialized"));

  initializeMotorSystem();
  Serial.println(F("[INIT] Motor control pins initialized"));

  loadEEPROMSettings();
  Serial.println(F("[INIT] EEPROM settings loaded"));

  initTractorKalman(kalman);
  Serial.println(F("[INIT] Kalman filter initialized"));

  fuzzyController.configure_for_crop_type(currentCrop);
  fuzzyController.configure_for_soil_type(SOIL_LOAMY);
  fuzzyController.configure_for_season(SEASON_KHARIF);
  Serial.println(F("[INIT] Fuzzy controller initialized"));

  initializeEnhancedWiFi();

  xTaskCreatePinnedToCore(
    enhancedGPSTask,
    "Enhanced_GPS_Task",
    8192,
    NULL,
    2,
    &taskGPSHandle,
    0
  );

  xTaskCreatePinnedToCore(
    enhancedMotorTask,
    "Enhanced_Motor_Task",
    8192,
    NULL,
    2,
    &taskMotorHandle,
    1
  );

  Serial.println(F("[INIT] Enhanced dual-core tasks created"));

  // Initialize system state
  controlState.motorRunning = false;
  controlState.gpsLocked = false;
  controlState.speedValid = false;
  controlState.filteredSpeed = 0.0f;
  controlState.rawSpeedKmh = 0.0f;
  controlState.targetRPM = 0.0f;
  controlState.actualRPM = 0.0f;
  controlState.satelliteCount = 0;
  controlState.gpsHDOP = 99.99f;
  controlState.soilMoisture = 50;
  controlState.motorTemp = 25;

  memset(&detailedStats, 0, sizeof(detailedStats));
  detailedStats.systemHealth = "Excellent";
  detailedStats.lastError = "None";
  detailedStats.fieldEfficiency = 95.0f;

  systemReady = true;
  Serial.println(F("[INIT] ==================== SYSTEM READY ===================="));
  Serial.println(F("[INIT] Type 'help' for commands"));
  Serial.println(F("[INIT] Current output mode: FIELD (type 'v' for verbose)"));
  addSystemLog("Multi-crop system initialization completed successfully");

  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print(F("System Ready"));
  lcd.setCursor(0, 1);
  lcd.print(cropConfigs[currentCrop].name);
  lcd.setCursor(0, 2);
  lcd.printf("IP: %s", WiFi.softAPIP().toString().c_str());
  lcd.setCursor(0, 3);
  lcd.print(F("Waiting for GPS..."));
}

// ==================== ARDUINO MAIN LOOP ====================
void loop() {
  handleEnhancedSerialCommands();

  if (millis() - lastTestModeMonitor > 500) {
    lastTestModeMonitor = millis();
    printSimpleFieldStatus();
    printSimpleHeartbeat();
  }

  if (millis() - lastDisplayUpdate > 2000) {
    lastDisplayUpdate = millis();
    updateEnhancedLCDDisplay();
  }

  if (millis() - lastSystemCheck > 5000) {
    lastSystemCheck = millis();
    // Use the function from SystemState.cpp, don't implement here
    performSystemHealthCheck();
  }

  if (millis() - lastEnvironmentalUpdate > 3000) {
    lastEnvironmentalUpdate = millis();
    updateEnvironmentalSensors();
  }

  if (getEmergencyStop()) {
    stopMotor();
    if (getTestMode()) {
      setTestMode(false);
      setTestSpeed(0.0f, false);
    }
    autoMode = false;
  }

  delay(10);
}

// ==================== ENHANCED TASK FUNCTIONS ====================
void enhancedGPSTask(void *parameter) {
    Serial.println(F("[TASK] Enhanced GPS task started on Core 0"));
    addSystemLog("Enhanced GPS task started on Core 0");

    while (true) {
        while (gpsSerial.available() > 0) {
            if (gps.encode(gpsSerial.read())) {
                updateGPSData();
            }
        }

        if (gps.location.isValid() && gps.speed.isValid()) {
            controlState.gpsLocked = true;
            controlState.satelliteCount = gps.satellites.value();
            controlState.gpsHDOP = gps.hdop.hdop();

            // ADDED: GPS connection detection
            if (lastSatelliteCount < 4 && controlState.satelliteCount >= 4) {
                gpsJustConnected = true;
                gpsConnectionTime = millis();
                gpsStabilized = false;
                Serial.println("[GPS] GPS lock acquired - stabilizing...");
                resetKalmanFilter(kalman);
            }
            lastSatelliteCount = controlState.satelliteCount;

            // ADDED: GPS stabilization check
            if (gpsJustConnected && !gpsStabilized) {
                unsigned long timeSinceConnection = millis() - gpsConnectionTime;
                
                // Wait 10 seconds for GPS to stabilize after connection
                if (timeSinceConnection > 10000) {
                    gpsStabilized = true;
                    gpsJustConnected = false;
                    Serial.println("[GPS] GPS stabilized - normal operation");
                } else {
                    // During stabilization period, don't process speed data
                    controlState.speedValid = false;
                    controlState.filteredSpeed = 0.0f;
                    controlState.rawSpeedKmh = 0.0f;
                    vTaskDelay(100 / portTICK_PERIOD_MS);
                    continue;
                }
            }

            if (!getTestMode() && gpsStabilized) {
                float speedKmh = gps.speed.kmph();
                controlState.rawSpeedKmh = speedKmh;
                float speedMs = speedKmh / 3.6f;

                // ADDED: Additional validation for stable operation
                if (controlState.satelliteCount >= 4 && controlState.gpsHDOP < 5.0f) {
                    processTractorGPSMeasurement(kalman, controlState, speedKmh,
                                               controlState.satelliteCount, controlState.gpsHDOP,
                                               true, 0, true);

                    controlState.filteredSpeed = kalman.speed;
                    controlState.speedValid = (speedMs > 0.1f);
                } else {
                    controlState.speedValid = false;
                }
            }
        } else {
            controlState.gpsLocked = false;
            lastSatelliteCount = 0;
            gpsStabilized = false;
            if (!getTestMode()) {
                controlState.speedValid = false;
                controlState.filteredSpeed = 0.0f;
                controlState.rawSpeedKmh = 0.0f;
            }
        }

        vTaskDelay(100 / portTICK_PERIOD_MS);
    }
}

void enhancedMotorTask(void *parameter) {
  Serial.println(F("[TASK] Enhanced motor task started on Core 1"));
  addSystemLog("Enhanced motor task started on Core 1");

  while (true) {
    if (!getEmergencyStop()) {
      if (getTestMode() && getTestSpeedSet()) {
        float testSpeed = safeState.testSpeedKmh / 3.6f;
        float targetRPM = calculateTargetRPM(testSpeed);
        controlState.targetRPM = targetRPM;
        int pwm = calculateAdvancedPWM(targetRPM, fuzzyControlEnabled);
        if (pwm > 0) {
          setEnhancedMotorForward(pwm);
          controlState.motorRunning = true;
        } else {
          stopMotor();
          controlState.motorRunning = false;
        }
      } else if (controlState.speedValid && !getTestMode()) {
        updateMotorControl();
      } else {
        stopMotor();
        controlState.motorRunning = false;
        controlState.targetRPM = 0.0f;
      }
    } else {
      stopMotor();
      controlState.motorRunning = false;
      controlState.targetRPM = 0.0f;
    }

    vTaskDelay(50 / portTICK_PERIOD_MS);
  }
}

// ==================== SYSTEM MONITORING FUNCTIONS ====================
void updateEnhancedLCDDisplay() {
  if (!systemReady) return;

  lcd.clear();
  lcd.setCursor(0, 0);
  if (getTestMode()) {
    lcd.print(F("TEST MODE ACTIVE"));
  } else if (controlState.gpsLocked) {
    lcd.printf("GPS OK SAT:%d", controlState.satelliteCount);
  } else {
    lcd.print(F("GPS SEARCHING..."));
  }

  lcd.setCursor(0, 1);
  lcd.printf("%s %.1fcm", cropConfigs[currentCrop].name, customSpacing * 100);

  lcd.setCursor(0, 2);
  if (getTestMode() && getTestSpeedSet()) {
    lcd.printf("%.1fkm/h RPM:%.0f", safeState.testSpeedKmh, controlState.targetRPM);
  } else {
    lcd.printf("%.1fkm/h RPM:%.0f", controlState.rawSpeedKmh, controlState.targetRPM);
  }

  lcd.setCursor(0, 3);
  lcd.print(controlState.motorRunning ? "RUN" : "STP");
  lcd.setCursor(4, 3);
  lcd.print(getEmergencyStop() ? "EMG" : "OK");
  lcd.setCursor(8, 3);
  lcd.print(fuzzyControlEnabled ? "FUZ" : "STD");
  lcd.setCursor(12, 3);
  lcd.printf("PWM:%d", getCurrentPWM());
}

void updateEnvironmentalSensors() {
  controlState.soilMoisture = 45 + (millis() % 20);
  controlState.motorTemp = 25 + (millis() % 15);
  detailedStats.totalDistance += (controlState.filteredSpeed * 3.0f / 1000.0f);
  detailedStats.fieldEfficiency = min(98.0f, 85.0f + (controlState.gpsLocked ? 10.0f : 0.0f));
}

// ==================== HELPER FUNCTIONS ====================
void updateGPSData() {
  if (verboseMode) {
    Serial.printf("[GPS] Lat: %.6f, Lng: %.6f, Speed: %.1f km/h, Sat: %d\n",
                  gps.location.lat(), gps.location.lng(),
                  gps.speed.kmph(), gps.satellites.value());
  }
}

void loadEEPROMSettings() {
  EEPROM.get(0, eepromData);
  if (eepromData.version == EEPROM_VERSION) {
    calib_a = eepromData.a;
    calib_b = eepromData.b;
    calibrated = true;
    currentCrop = (CropType)eepromData.selectedCrop;
    if (eepromData.selectedCrop >= 0 && eepromData.selectedCrop < CROP_COUNT) {
      customSpacing = eepromData.customSpacing[eepromData.selectedCrop];
    } else {
      customSpacing = 0.20f;
    }
    Serial.println(F("[EEPROM] Valid calibration data loaded"));
    addSystemLog("Calibration data loaded from EEPROM");
  } else {
    calib_a = 1.0f;
    calib_b = 0.0f;
    calibrated = false;
    currentCrop = CROP_WHEAT;
    customSpacing = 0.20f;
    Serial.println(F("[EEPROM] No valid data found, using defaults"));
    addSystemLog("Using default settings - calibration needed");
  }
}
