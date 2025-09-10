/*
#include "KalmanFilter.h"
#include "Config.h"
#include <Arduino.h>
#include <math.h>

SeedingControlState seedingControl;

// ==================== ADAPTIVE LEARNING SYSTEM ====================
struct AdaptiveLearningState {
    float spacingErrors[LEARNING_SAMPLE_SIZE];
    float avgSpacingError = 0;
    int sampleIndex = 0;
    int sampleCount = 0;
    float gainAdjustmentFactor = 1.0f;
    float filterResponseFactor = 1.0f;
    unsigned long lastLearningUpdate = 0;
    bool learningEnabled = true;
};

static AdaptiveLearningState learningState;

// ==================== ENHANCED GPS VALIDATION ====================
bool isValidTractorGPSData(float speed_kmh, int satellites, float hdop,
                           bool hasValidFix, unsigned long dataAge) {
    if (!hasValidFix) return false;
    if (satellites < GPS_MIN_SATELLITES) return false;
    if (hdop <= 0 || hdop > GPS_MAX_HDOP) return false;
    if (dataAge > GPS_DATA_MAX_AGE + 1200) return false; // More lenient
    if (speed_kmh < 0 || speed_kmh > 25.0f) return false;
    return true;
}

// ==================== IMPROVED GPS QUALITY CALCULATION ====================
float calculateGPSQualityScore(int satellites, float hdop, unsigned long dataAge) {
    float score = 1.0f;
    
    // Satellite contribution with smoother scaling
    if (satellites >= 10) score *= 1.0f;
    else if (satellites >= 8) score *= 0.92f;
    else if (satellites >= 6) score *= 0.78f;
    else if (satellites >= 4) score *= 0.60f;
    else if (satellites >= 3) score *= 0.35f; // More lenient for 3 satellites
    else score *= 0.15f;
    
    // HDOP contribution with realistic field expectations
    if (hdop <= 1.5f) score *= 1.0f;
    else if (hdop <= 2.5f) score *= 0.85f;
    else if (hdop <= 4.0f) score *= 0.65f;
    else if (hdop <= 6.0f) score *= 0.45f;
    else if (hdop <= 10.0f) score *= 0.25f;
    else score *= 0.10f; // Don't completely reject very poor HDOP
    
    // Data age contribution
    if (dataAge <= 300) score *= 1.0f;
    else if (dataAge <= 800) score *= 0.90f;
    else if (dataAge <= 1500) score *= 0.75f;
    else score *= 0.60f;
    
    return constrain(score, 0.10f, 1.0f); // Never go below 10%
}

// ==================== ADAPTIVE LEARNING FUNCTIONS ====================
void updateAdaptiveLearning(float actualSpacing, float targetSpacing) {
    if (!learningState.learningEnabled) return;
    
    float spacingError = abs(actualSpacing - targetSpacing) / targetSpacing;
    
    // Add to circular buffer
    learningState.spacingErrors[learningState.sampleIndex] = spacingError;
    learningState.sampleIndex = (learningState.sampleIndex + 1) % LEARNING_SAMPLE_SIZE;
    learningState.sampleCount = min(learningState.sampleCount + 1, LEARNING_SAMPLE_SIZE);
    
    // Calculate average error
    float totalError = 0;
    for (int i = 0; i < learningState.sampleCount; i++) {
        totalError += learningState.spacingErrors[i];
    }
    learningState.avgSpacingError = totalError / learningState.sampleCount;
    
    // Update parameters if we have enough samples
    if (learningState.sampleCount >= LEARNING_SAMPLE_SIZE && 
        millis() - learningState.lastLearningUpdate > 10000) {
        
        if (learningState.avgSpacingError > SPACING_ERROR_TOLERANCE) {
            // Increase responsiveness if error is high
            learningState.gainAdjustmentFactor += LEARNING_RATE;
            learningState.filterResponseFactor += LEARNING_RATE * 0.5f;
        } else if (learningState.avgSpacingError < SPACING_ERROR_TOLERANCE * 0.5f) {
            // Decrease responsiveness if error is very low (might be over-responding)
            learningState.gainAdjustmentFactor -= LEARNING_RATE * 0.5f;
            learningState.filterResponseFactor -= LEARNING_RATE * 0.3f;
        }
        
        // Constrain adjustments
        learningState.gainAdjustmentFactor = constrain(learningState.gainAdjustmentFactor, 
                                                      1.0f - MAX_GAIN_ADJUSTMENT, 
                                                      1.0f + MAX_GAIN_ADJUSTMENT);
        learningState.filterResponseFactor = constrain(learningState.filterResponseFactor, 
                                                      0.8f, 1.5f);
        
        learningState.lastLearningUpdate = millis();
        
        Serial.printf("Learning Update - Avg Error: %.3f%%, Gain Factor: %.3f\n", 
                     learningState.avgSpacingError * 100, learningState.gainAdjustmentFactor);
    }
}

// ==================== ENHANCED SEEDING STATE MANAGEMENT ====================
// Add these functions to KalmanFilter.cpp:

void resetKalmanFilter(KalmanState &kalman) {
    kalman.speed = 0;
    kalman.accel = 0;
    kalman.P[0][0] = 0.5f;
    kalman.P[0][1] = 0;
    kalman.P[1][0] = 0;
    kalman.P[1][1] = 0.05f;
    kalman.lastUpdate = millis();
    kalman.initialized = true;
    kalman.vibrationLevel = 0;
    kalman.inTurn = false;
    kalman.avgAccel = 0;
    for (int i = 0; i < 5; i++) {
        kalman.speedBuffer[i] = 0;
    }
    kalman.bufferIndex = 0;
}

bool isValidSpeedReading(float newSpeed, float lastSpeed, float deltaTime) {
    if (deltaTime <= 0) return true;
    float speedChange = fabs(newSpeed - lastSpeed);
    float maxChange = KALMAN_MAX_SPEED_CHANGE_RATE * (deltaTime / 1000.0f);
    return speedChange <= maxChange;
}

float calculateTractorMeasurementNoise(int satellites, float hdop, float speedKmh, 
                                     unsigned long dataAge, bool inField, float gpsQuality) {
    float R = TRACTOR_KALMAN_R_BASE;
    
    // Adjust based on GPS quality
    R *= (1.0f / max(gpsQuality, 0.1f));
    
    // Speed-dependent noise
    if (speedKmh < 0.5f) R *= 0.5f;
    else if (speedKmh < 2.0f) R *= 0.8f;
    
    // Field conditions
    if (inField) R *= 1.2f;
    
    return constrain(R, 0.05f, 1.0f);
}

void tractorKalmanUpdate(KalmanState &kalman, float measurement, float R_variance,
                        float speedKmh, float gpsQuality) {
    if (!kalman.initialized) return;
    
    float speedMs = measurement / 3.6f;
    float innovation = speedMs - kalman.speed;
    float S = kalman.P[0][0] + R_variance;
    
    if (S < 0.001f) return;
    
    float K0 = kalman.P[0][0] / S;
    float K1 = kalman.P[1][0] / S;
    
    kalman.speed += K0 * innovation;
    kalman.accel += K1 * innovation;
    
    // Update covariance
    kalman.P[0][0] = (1.0f - K0) * kalman.P[0][0];
    kalman.P[0][1] = (1.0f - K0) * kalman.P[0][1];
    kalman.P[1][0] = kalman.P[1][0] - K1 * kalman.P[0][0];
    kalman.P[1][1] = kalman.P[1][1] - K1 * kalman.P[0][1];
    
    // Constrain values
    kalman.speed = constrain(kalman.speed, 0.0f, 15.0f / 3.6f);
    kalman.accel = constrain(kalman.accel, -3.0f, 3.0f);
}

void applyTractorPostProcessing(KalmanState &kalman, ControlState &control) {
    // Apply final filtering and constraints
    if (kalman.speed < KALMAN_MIN_SPEED_THRESHOLD / 3.6f) {
        kalman.speed = 0;
        kalman.accel *= 0.5f;
    }
    
    // Update control state
    control.filteredSpeed = kalman.speed;
    control.acceleration = kalman.accel;
}

void updateSeedingState(KalmanState &kalman, ControlState &control, float gpsQuality) {
    unsigned long now = millis();
    float speedKmh = control.filteredSpeed * 3.6f;
    bool previousMotorState = seedingControl.motorShouldRun;
    
    // GPS quality check
    if (gpsQuality < MIN_GPS_QUALITY_SCORE) {
        if (seedingControl.currentState != SEEDING_GPS_POOR) {
            seedingControl.currentState = SEEDING_GPS_POOR;
            seedingControl.stateChangeTime = now;
            Serial.println("SEEDING PAUSED - Poor GPS quality");
        }
        seedingControl.motorShouldRun = false;
        return;
    }
    
    switch (seedingControl.currentState) {
        case SEEDING_GPS_POOR:
            // Wait for GPS to improve
            if (gpsQuality >= MIN_GPS_QUALITY_SCORE * 1.2f) { // Hysteresis
                seedingControl.currentState = SEEDING_STABILIZING;
                seedingControl.stateChangeTime = now;
                Serial.println("GPS quality improved - stabilizing");
            }
            seedingControl.motorShouldRun = false;
            break;
            
        case SEEDING_ACTIVE:
            // Check for stop condition
            if (speedKmh < STOP_DETECTION_THRESHOLD) {
                if (seedingControl.lastMotorStopTime == 0) {
                    seedingControl.lastMotorStopTime = now;
                } else if (now - seedingControl.lastMotorStopTime > STOP_DETECTION_TIME) {
                    seedingControl.currentState = SEEDING_PAUSED_STOP;
                    seedingControl.stateChangeTime = now;
                    Serial.println("SEEDING PAUSED - Tractor stopped");
                }
                seedingControl.motorShouldRun = false;
            }
            // Check for turn condition (with improved logic)
            else if (kalman.inTurn && speedKmh > 1.0f) { // Only stop for turns at higher speeds
                if (now - seedingControl.stateChangeTime > TURN_MOTOR_STOP_DELAY) {
                    seedingControl.currentState = SEEDING_PAUSED_TURN;
                    seedingControl.stateChangeTime = now;
                    Serial.printf("SEEDING PAUSED - Turn detected at %.1f km/h\n", speedKmh);
                }
                seedingControl.motorShouldRun = false;
            }
            // Normal operation
            else {
                seedingControl.lastMotorStopTime = 0; // Reset stop timer
                seedingControl.motorShouldRun = true;
                seedingControl.lastStableSpeed = speedKmh;
            }
            break;
            
        case SEEDING_PAUSED_TURN:
            // Wait for turn to complete
            if (!kalman.inTurn) {
                if (now - seedingControl.stateChangeTime > TURN_MOTOR_RESUME_DELAY) {
                    if (speedKmh > START_DETECTION_THRESHOLD) {
                        seedingControl.currentState = SEEDING_ACTIVE;
                        seedingControl.stateChangeTime = now;
                        Serial.println("SEEDING RESUMED - Turn completed");
                    }
                }
            }
            seedingControl.motorShouldRun = false;
            break;
            
        case SEEDING_PAUSED_STOP:
            // Check for restart
            if (speedKmh > START_DETECTION_THRESHOLD) {
                seedingControl.currentState = SEEDING_STABILIZING;
                seedingControl.stateChangeTime = now;
                seedingControl.lastSpeedStableTime = now;
                Serial.printf("Restart detected - stabilizing at %.1f km/h\n", speedKmh);
            }
            seedingControl.motorShouldRun = false;
            break;
            
        case SEEDING_STABILIZING:
            // Wait for speed to stabilize after restart
            if (speedKmh > START_DETECTION_THRESHOLD) {
                float speedChange = abs(speedKmh - seedingControl.lastStableSpeed);
                if (speedChange < 0.3f) { // Speed is stable
                    seedingControl.lastSpeedStableTime = now;
                }
                seedingControl.lastStableSpeed = speedKmh;
                
                if (now - seedingControl.lastSpeedStableTime > START_SPEED_STABLE_TIME) {
                    if (now - seedingControl.stateChangeTime > START_RESUME_DELAY) {
                        seedingControl.currentState = SEEDING_ACTIVE;
                        seedingControl.stateChangeTime = now;
                        Serial.printf("SEEDING RESUMED - Speed stable at %.1f km/h\n", speedKmh);
                    }
                }
            } else {
                // Speed dropped again
                seedingControl.currentState = SEEDING_PAUSED_STOP;
                seedingControl.stateChangeTime = now;
            }
            seedingControl.motorShouldRun = false;
            break;
    }
    
    // Update control state
    control.motorRunning = seedingControl.motorShouldRun;
    
    // Log state changes
    if (previousMotorState != seedingControl.motorShouldRun) {
        Serial.printf("Motor state changed: %s -> %s\n", 
                     previousMotorState ? "ON" : "OFF",
                     seedingControl.motorShouldRun ? "ON" : "OFF");
    }
}

// ==================== IMPROVED RESET LOGIC ====================
void checkAndResetIfNeeded(KalmanState &kalman, float measurement, float deltaTime) {
    static int resetCounter = 0;
    static unsigned long lastResetTime = 0;
    static float persistentErrorSum = 0;
    
    unsigned long now = millis();
    
    // Prevent excessive resets
    if (seedingControl.consecutiveResets >= MAX_CONSECUTIVE_RESETS) {
        if (now - seedingControl.lastResetTime < RESET_RECOVERY_TIME) {
            return; // In recovery period
        } else {
            seedingControl.consecutiveResets = 0; // Reset counter after recovery
        }
    }
    
    // More conservative reset timing
    if (now - lastResetTime < GPS_RESET_PREVENTION_TIME) return;
    
    float predictedSpeed = kalman.speed + kalman.accel * deltaTime;
    float innovation = fabs(measurement - predictedSpeed * 3.6f);
    
    // Adaptive reset thresholds based on GPS quality and speed
    float resetThreshold;
    if (measurement < 0.5f) {
        resetThreshold = 1.5f; // Very conservative at low speeds
    } else if (measurement < 2.0f) {
        resetThreshold = 3.0f; // Conservative for working speeds
    } else {
        resetThreshold = 5.0f; // Standard threshold for higher speeds
    }
    
    // Adjust threshold based on consecutive resets
    resetThreshold *= (1.0f + seedingControl.consecutiveResets * 0.5f);
    
    if (innovation > resetThreshold) {
        resetCounter++;
        persistentErrorSum += innovation;
    } else {
        resetCounter = max(0, resetCounter - 1);
        persistentErrorSum *= 0.85f;
    }
    
    // Reset only after persistent large errors
    if (resetCounter >= 6 && persistentErrorSum > 20.0f) {
        resetKalmanFilter(kalman);
        resetCounter = 0;
        persistentErrorSum = 0;
        lastResetTime = now;
        seedingControl.consecutiveResets++;
        seedingControl.lastResetTime = now;
        Serial.printf("Kalman reset #%d - Innovation: %.1f km/h\n", 
                     seedingControl.consecutiveResets, innovation);
    }
}

// ==================== ENHANCED INITIALIZATION ====================
void initTractorKalman(KalmanState &kalman) {
    kalman.speed = 0;
    kalman.accel = 0;
    
    // Conservative initial covariance
    kalman.P[0][0] = 0.5f;
    kalman.P[0][1] = 0;
    kalman.P[1][0] = 0;
    kalman.P[1][1] = 0.05f;
    
    kalman.lastUpdate = millis();
    kalman.initialized = true;
    
    for (int i = 0; i < 5; i++) {
        kalman.speedBuffer[i] = 0;
    }
    kalman.bufferIndex = 0;
    kalman.vibrationLevel = 0;
    kalman.inTurn = false;
    kalman.avgAccel = 0;
    
    // Initialize seeding control
    seedingControl.currentState = SEEDING_STABILIZING;
    seedingControl.stateChangeTime = millis();
    seedingControl.motorShouldRun = false;
}

// ==================== IMPROVED TURN DETECTION ====================
void detectTractorConditions(KalmanState &kalman, float currentSpeed) {
    kalman.speedBuffer[kalman.bufferIndex] = currentSpeed;
    kalman.bufferIndex = (kalman.bufferIndex + 1) % 5;
    
    // Weighted statistics
    float weights[5] = {0.4f, 0.3f, 0.15f, 0.1f, 0.05f};
    float weightedMean = 0, totalWeight = 0;
    
    for (int i = 0; i < 5; i++) {
        int idx = (kalman.bufferIndex - 1 - i + 5) % 5;
        weightedMean += kalman.speedBuffer[idx] * weights[i];
        totalWeight += weights[i];
    }
    weightedMean /= totalWeight;
    
    float weightedVariance = 0;
    for (int i = 0; i < 5; i++) {
        int idx = (kalman.bufferIndex - 1 - i + 5) % 5;
        float diff = kalman.speedBuffer[idx] - weightedMean;
        weightedVariance += diff * diff * weights[i];
    }
    weightedVariance /= totalWeight;
    kalman.vibrationLevel = sqrt(weightedVariance);
    
    // Improved turn detection with speed-dependent thresholds
    bool accelTurn = fabs(kalman.accel) > TURN_ACCELERATION_THRESHOLD;
    bool varianceTurn = kalman.vibrationLevel > TURN_SPEED_VARIANCE_THRESHOLD;
    
    // Speed change rate detection
    static float lastMeanSpeed = 0;
    static unsigned long lastMeanTime = 0;
    unsigned long now = millis();
    bool speedChangeTurn = false;
    
    if (now > lastMeanTime && (now - lastMeanTime) > 200) {
        float timeDelta = (now - lastMeanTime) / 1000.0f;
        float speedChangeRate = fabs(weightedMean - lastMeanSpeed) / timeDelta;
        
        // Adaptive threshold based on current speed
        float changeThreshold = (weightedMean > 2.0f) ? 0.5f : 0.3f;
        speedChangeTurn = (speedChangeRate > changeThreshold);
        
        lastMeanSpeed = weightedMean;
        lastMeanTime = now;
    }
    
    // Turn detection with minimum speed requirement
    kalman.inTurn = (accelTurn || varianceTurn || speedChangeTurn) && (weightedMean > 0.5f);
    
    // Smooth acceleration averaging
    kalman.avgAccel = kalman.avgAccel * 0.85f + kalman.accel * 0.15f;
}

// ==================== CONTINUE WITH EXISTING FUNCTIONS ====================
// (The remaining functions: tractorKalmanPredict, tractorKalmanUpdate, 
//  calculateTractorMeasurementNoise, applyTractorPostProcessing, etc. 
//  remain the same as in your current implementation but with adaptive 
//  learning integration where appropriate)

void tractorKalmanPredict(KalmanState &kalman, float dt) {
    if (!kalman.initialized || dt <= 0.001f || dt > 2.0f) return;
    
    float speedPred = kalman.speed + kalman.accel * dt;
    float currentSpeedKmh = kalman.speed * 3.6f;
    
    // Time-dependent decay with learning adaptation
    float timeFactor = constrain(dt / 0.5f, 0.5f, 2.0f);
    float accelDecay;
    
    if (currentSpeedKmh < 0.2f) {
        accelDecay = pow(0.50f, timeFactor);
    } else if (currentSpeedKmh < 0.6f) {
        accelDecay = pow(0.70f, timeFactor);
    } else if (currentSpeedKmh < 1.5f) {
        accelDecay = pow(0.80f, timeFactor);
    } else {
        accelDecay = pow(0.88f, timeFactor);
    }
    
    float accelPred = kalman.accel * accelDecay;
    accelPred = constrain(accelPred, -2.0f, 2.0f);
    
    // Apply adaptive learning to process noise
    float P00 = kalman.P[0][0];
    float P01 = kalman.P[0][1];
    float P10 = kalman.P[1][0];
    float P11 = kalman.P[1][1];
    
    float adaptiveQ_speed = TRACTOR_KALMAN_Q_SPEED * learningState.filterResponseFactor;
    float adaptiveQ_accel = TRACTOR_KALMAN_Q_ACCEL * learningState.filterResponseFactor;
    
    // Speed-dependent noise scaling
    float timeNoiseFactor = 1.0f + dt * 0.5f;
    
    if (currentSpeedKmh < 0.15f) {
        adaptiveQ_speed *= 0.08f * timeNoiseFactor;
        adaptiveQ_accel *= 0.05f * timeNoiseFactor;
    } else if (currentSpeedKmh < 0.4f) {
        adaptiveQ_speed *= 0.15f * timeNoiseFactor;
        adaptiveQ_accel *= 0.10f * timeNoiseFactor;
    } else if (currentSpeedKmh < 1.0f) {
        adaptiveQ_speed *= 0.30f * timeNoiseFactor;
        adaptiveQ_accel *= 0.20f * timeNoiseFactor;
    } else if (currentSpeedKmh < 2.5f) {
        adaptiveQ_speed *= 0.50f * timeNoiseFactor;
        adaptiveQ_accel *= 0.35f * timeNoiseFactor;
    } else {
        adaptiveQ_speed *= 0.80f * timeNoiseFactor;
        adaptiveQ_accel *= 0.60f * timeNoiseFactor;
    }
    
    // Condition-based adjustments
    if (kalman.vibrationLevel > TRACTOR_VIBRATION_FILTER * 0.6f) {
        adaptiveQ_speed *= 0.60f;
    }
    
    if (kalman.inTurn) {
        adaptiveQ_accel *= 2.2f;
        adaptiveQ_speed *= 1.4f;
    }
    
    // Update covariance
    kalman.P[0][0] = P00 + dt * (P10 + P01) + dt * dt * P11 + adaptiveQ_speed;
    kalman.P[0][1] = P01 + dt * P11;
    kalman.P[1][0] = P10 + dt * P11;
    kalman.P[1][1] = P11 + adaptiveQ_accel;
    
    kalman.P[0][0] = max(kalman.P[0][0], 0.0002f);
    kalman.P[1][1] = max(kalman.P[1][1], 0.0002f);
    kalman.P[0][0] = min(kalman.P[0][0], 2.0f);
    kalman.P[1][1] = min(kalman.P[1][1], 0.5f);
    
    kalman.speed = constrain(speedPred, 0.0f, 18.0f / 3.6f);
    kalman.accel = accelPred;
    
    detectTractorConditions(kalman, kalman.speed);
}

// ==================== MAIN PROCESSING FUNCTION ====================
void processTractorGPSMeasurement(KalmanState &kalman, ControlState &control,
                                float rawSpeedKmh, int satellites, float hdop,
                                bool hasValidFix, unsigned long dataAge, bool inField) {
    static float lastValidSpeed = 0;
    static unsigned long lastUpdateTime = 0;
    static float speedTrend = 0;
    static int invalidReadings = 0;
    
    unsigned long currentTime = millis();
    float deltaTime = currentTime - lastUpdateTime;
    
    // Enhanced validation
    if (!isValidTractorGPSData(rawSpeedKmh, satellites, hdop, hasValidFix, dataAge)) {
        control.speedValid = false;
        invalidReadings++;
        if (invalidReadings > 15) {
            Serial.printf("GPS quality degraded - Sat:%d HDOP:%.1f Age:%lu\n", 
                         satellites, hdop, dataAge);
            invalidReadings = 0;
        }
        return;
    }
    
    invalidReadings = 0;
    
    // Calculate GPS quality
    float gpsQuality = calculateGPSQualityScore(satellites, hdop, dataAge);
    
    // Enhanced speed validation with trend analysis
    if (!isValidSpeedReading(rawSpeedKmh, lastValidSpeed, deltaTime)) {
        float interpolationFactor = constrain(deltaTime / 1000.0f, 0.0f, 0.8f);
        interpolationFactor *= gpsQuality;
        
        float trendPrediction = lastValidSpeed + speedTrend * (deltaTime / 1000.0f);
        rawSpeedKmh = lastValidSpeed * (1.0f - interpolationFactor * 0.5f) +
                      rawSpeedKmh * (interpolationFactor * 0.3f) +
                      trendPrediction * (interpolationFactor * 0.2f);
    } else {
        if (deltaTime > 0) {
            float newTrend = (rawSpeedKmh - lastValidSpeed) / (deltaTime / 1000.0f);
            speedTrend = speedTrend * 0.7f + newTrend * 0.3f;
            speedTrend = constrain(speedTrend, -3.0f, 3.0f);
        }
        lastValidSpeed = rawSpeedKmh;
    }
    
    if (!kalman.initialized) {
        initTractorKalman(kalman);
    }
    
    if (deltaTime > 0) {
        checkAndResetIfNeeded(kalman, rawSpeedKmh, deltaTime / 1000.0f);
    }
    
    if (deltaTime > 0 && deltaTime < 3000) {
        tractorKalmanPredict(kalman, deltaTime / 1000.0f);
    }
    
    float R = calculateTractorMeasurementNoise(satellites, hdop, rawSpeedKmh, 
                                             dataAge, inField, gpsQuality);
    
    tractorKalmanUpdate(kalman, rawSpeedKmh, R, rawSpeedKmh, gpsQuality);
    applyTractorPostProcessing(kalman, control);
    
    // Update seeding state management
    updateSeedingState(kalman, control, gpsQuality);
    
    control.speedValid = true;
    control.gpsLocked = true;
    control.satelliteCount = satellites;
    control.gpsHDOP = hdop;
    lastUpdateTime = currentTime;
}

// ==================== ADD TO YOUR MAIN LOOP ====================

// Call this from your main loop to provide spacing feedback for learning
void provideSeedSpacingFeedback(float actualSpacing, float targetSpacing) {
    updateAdaptiveLearning(actualSpacing, targetSpacing);
}

// Call this to get the current seeding recommendation
bool shouldSeedingMotorRun() {
    return seedingControl.motorShouldRun;
}

// Call this to get the current seeding state for display
const char* getSeedingStateString() {
    switch (seedingControl.currentState) {
        case SEEDING_ACTIVE: return "ACTIVE";
        case SEEDING_PAUSED_TURN: return "PAUSED-TURN";
        case SEEDING_PAUSED_STOP: return "PAUSED-STOP";
        case SEEDING_STABILIZING: return "STABILIZING";
        case SEEDING_GPS_POOR: return "GPS-POOR";
        default: return "UNKNOWN";
    }
}
*/