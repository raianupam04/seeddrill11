#ifndef KALMANFILTER_H
#define KALMANFILTER_H

#include "Config.h"

// Use Arduino-style constants that work with your Config.h
bool isValidGPSData(float speed_kmh, int satellites, float hdop, bool hasValidFix) {
    return hasValidFix && 
           satellites >= GPS_MIN_SATELLITES &&
           hdop > 0 && hdop <= GPS_MAX_HDOP &&
           speed_kmh >= 0 && speed_kmh <= 25.0f; // Use direct value instead of undefined constant
}

void initKalman(KalmanState &kalman) {
    kalman.speed = 0;
    kalman.accel = 0;
    kalman.P[0][0] = 1.0f;
    kalman.P[0][1] = 0;
    kalman.P[1][0] = 0;
    kalman.P[1][1] = 0.1f;
    kalman.lastUpdate = millis();
    kalman.initialized = true;
}

void kalmanPredict(KalmanState &kalman, float dt) {
    if (!kalman.initialized || dt <= 0.001f || dt > 2.0f) return;
    
    // Simple prediction - Arduino style
    float speed_pred = kalman.speed + kalman.accel * dt;
    float accel_decay = max(0.95f, 1.0f - dt * 0.1f);
    float accel_pred = kalman.accel * accel_decay;
    
    float P00 = kalman.P[0][0];
    float P01 = kalman.P[0][1];
    float P10 = kalman.P[1][0];
    float P11 = kalman.P[1][1];
    
    // Use updated constants from Config.h
    float speedKmh = kalman.speed * 3.6f;
    float adaptiveQ_speed = TRACTOR_KALMAN_Q_SPEED;
    if (speedKmh < TRACTOR_CRAWL_THRESHOLD) {
        adaptiveQ_speed *= 0.7f; // More responsive at low speeds
    }
    
    kalman.P[0][0] = P00 + dt * (P10 + P01) + dt * dt * P11 + adaptiveQ_speed;
    kalman.P[0][1] = P01 + dt * P11;
    kalman.P[1][0] = P10 + dt * P11;
    kalman.P[1][1] = P11 + TRACTOR_KALMAN_Q_ACCEL;
    
    kalman.P[0][0] = max(kalman.P[0][0], 0.001f);
    kalman.P[1][1] = max(kalman.P[1][1], 0.001f);
    
    kalman.speed = constrain(speed_pred, 0.0f, 25.0f/3.6f); // Direct value
    kalman.accel = constrain(accel_pred, -5.0f, 5.0f);
}

void kalmanUpdate(KalmanState &kalman, float measurement, float R_variance) {
    if (!kalman.initialized) {
        kalman.speed = measurement;
        kalman.accel = 0;
        kalman.P[0][0] = 1.0f;
        kalman.P[0][1] = 0;
        kalman.P[1][0] = 0;
        kalman.P[1][1] = 0.1f;
        kalman.initialized = true;
        return;
    }
    
    // Original Arduino update logic
    float y = measurement - kalman.speed;
    float S = kalman.P[0][0] + R_variance;
    if (S < 1e-6f) S = 1e-6f;
    
    float K0 = kalman.P[0][0] / S;
    float K1 = kalman.P[1][0] / S;
    
    K0 = constrain(K0, 0.0f, 1.0f);
    K1 = constrain(K1, -2.0f, 2.0f);
    
    kalman.speed += K0 * y;
    kalman.accel += K1 * y;
    
    float P00 = kalman.P[0][0];
    float P01 = kalman.P[0][1];
    float P10 = kalman.P[1][0];
    float P11 = kalman.P[1][1];
    
    kalman.P[0][0] = (1.0f - K0) * P00;
    kalman.P[0][1] = (1.0f - K0) * P01;
    kalman.P[1][0] = P10 - K1 * P00;
    kalman.P[1][1] = P11 - K1 * P01;
    
    kalman.P[0][0] = max(kalman.P[0][0], 0.001f);
    kalman.P[1][1] = max(kalman.P[1][1], 0.001f);
    
    kalman.speed = constrain(kalman.speed, 0.0f, 25.0f/3.6f);
    kalman.accel = constrain(kalman.accel, -5.0f, 5.0f);
}

// Simple GPS processing compatible with your existing code
void processGPSMeasurement(KalmanState &kalman, ControlState &control,
                          float rawSpeedKmh, int satellites, float hdop,
                          bool hasValidFix) {
    static unsigned long lastProcessTime = 0;
    unsigned long currentTime = millis();
    
    control.rawSpeedKmh = rawSpeedKmh;
    
    if (!isValidGPSData(rawSpeedKmh, satellites, hdop, hasValidFix)) {
        control.gpsLocked = false;
        return;
    }
    
    float rawSpeedMs = rawSpeedKmh / 3.6f;
    float dt = (currentTime - lastProcessTime) / 1000.0f;
    
    if (dt > 0.01f && dt < 2.0f) {
        kalmanPredict(kalman, dt);
    }
    
    // Simple adaptive R - using Config.h constants
    float adaptiveR = TRACTOR_KALMAN_R_BASE;
    
    if (rawSpeedKmh < TRACTOR_CRAWL_THRESHOLD) {
        adaptiveR *= 0.7f; // More responsive at low speeds
    }
    
    // Simple HDOP adjustment  
    if (hdop > 1.5f && hdop < 10.0f) {
        adaptiveR += (hdop - 1.5f) * 0.02f;
    }
    
    kalmanUpdate(kalman, rawSpeedMs, adaptiveR);
    
    control.gpsLocked = true;
    control.satelliteCount = satellites;
    control.gpsHDOP = hdop;
    control.lastGPSUpdate = currentTime;
    kalman.lastUpdate = currentTime;
    lastProcessTime = currentTime;
}

void updateSpeedFiltering(ControlState &control, KalmanState &kalman) {
    if (testMode) {
        control.filteredSpeed = control.currentSpeed;
        control.acceleration = 0;
        control.speedValid = true;
        return;
    }
    
    unsigned long currentTime = millis();
    unsigned long timeSinceGPS = currentTime - control.lastGPSUpdate;
    
    if (timeSinceGPS > GPS_TIMEOUT_MS) {
        control.gpsLocked = false;
    } else {
        control.gpsLocked = true;
        control.speedValid = true;
        control.systemReady = true;
    }
    
    control.filteredSpeed = kalman.speed;
    control.acceleration = kalman.accel;
    
    // Simple zero speed handling
    if (kalman.speed < KALMAN_MIN_SPEED_THRESHOLD) {
        kalman.speed = 0;
        kalman.accel = 0;
        control.filteredSpeed = 0;
        control.acceleration = 0;
    }
    
    control.filteredSpeed = constrain(control.filteredSpeed, 0.0f, 25.0f/3.6f);
}

// Compatibility functions for your existing code
void initTractorKalman(KalmanState &kalman) {
    initKalman(kalman);
}

void processTractorGPSMeasurement(KalmanState &kalman, ControlState &control,
                                 float rawSpeedKmh, int satellites, float hdop,
                                 bool hasValidFix, unsigned long dataAge, bool inField = true) {
    // Ignore extra parameters and use simple version
    processGPSMeasurement(kalman, control, rawSpeedKmh, satellites, hdop, hasValidFix);
}

void resetKalmanFilter(KalmanState &kalman) {
    initKalman(kalman);
}

#endif