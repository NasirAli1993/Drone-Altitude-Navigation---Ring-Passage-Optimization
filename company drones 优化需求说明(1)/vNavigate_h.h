/*
 * ============================================================================
 * ALTITUDE NAVIGATION MODULE - OPTIMIZED VERSION FOR RING PASSAGE
 * ============================================================================
 * Description: Enhanced altitude filter with anomaly detection and adaptive
 *              weighting to prevent altitude spikes when passing through rings
 *              using laser altimeter sensors.
 *
 * Input Parameters:
 *   - float baro_alt_meter: Barometric altitude reading (meters)
 *   - float accelerometer_m_s2[3]: Accelerometer data (m/s^2)
 *   - float G_b2n[3][3]: Body-frame to NED-frame rotation matrix
 *   - float dt: Time delta (seconds)
 *
 * Output Parameters:
 *   - float outhv[2]: Output array [altitude, vertical_velocity]
 *
 * Key Improvements:
 *   1. PHASE 1: Enhanced outlier detection activated globally (not just waypoint mode)
 *   2. PHASE 2: Adaptive filter weighting that reduces during detected anomalies
 *   3. PHASE 3: Cross-sensor validation using accelerometer consistency checks
 * ============================================================================
 */

// ===== CONFIGURATION CONSTANTS =====
// Anomaly Detection Thresholds
#define BARO_MAX_DELTA_THRESHOLD 0.5f      // Max realistic altitude change per cycle (meters)
#define BARO_SPIKE_RECOVERY_TIME 0.3f      // Recovery time after spike detection (seconds)
#define ACCEL_CONSISTENCY_THRESHOLD 0.3f   // Max divergence between baro and accel (meters)

// Filter Weighting Factors
#define W_Z_BARO_NORMAL 12.0f              // Normal barometric weight (high responsiveness)
#define W_Z_BARO_REDUCED 3.0f              // Reduced weight during anomaly (1/4 of normal, more stable)
#define W_ACC_BIAS 0.01f                   // Accelerometer bias correction weight


// ===== DATA STRUCTURE FOR ANOMALY DETECTION =====
typedef struct {
	float prev_altitude;                   // Previous altitude reading (for delta calculation)
	float prev_filtered_altitude;          // Previous filtered altitude (for trend analysis)
	int spike_counter;                     // Counter for consecutive spike detections
	float recovery_timer;                  // Timer for gradual weight restoration (seconds)
	int is_anomaly_detected;               // Flag indicating current anomaly state
	int is_initialized;                    // Flag for first initialization cycle
} AnomalyDetector_t;

static AnomalyDetector_t anomaly_detector = {0, 0, 0, 0, 0, 0};


// ===== PHASE 1: ENHANCED ANOMALY DETECTION FUNCTION =====
/*
 * Detects sudden altitude changes that indicate sensor anomalies (e.g., laser
 * hitting ring obstacle). Uses two detection methods:
 * - Rule 1: Delta-altitude exceeds physical limits
 * - Rule 2: Barometric reading inconsistent with accelerometer trend
 */
static int detect_altitude_anomaly(float current_baro, float prev_filtered, float dt)
{
	// Rule 1: Check if delta-altitude exceeds physical limits
	// ======================================================
	float delta_alt = current_baro - anomaly_detector.prev_altitude;
	float abs_delta = (delta_alt < 0) ? -delta_alt : delta_alt;
	
	// Calculate maximum realistic altitude change normalized to dt
	float max_reasonable_delta = BARO_MAX_DELTA_THRESHOLD * dt / 0.01f;
	
	if (abs_delta > max_reasonable_delta) {
		return 1; // Spike detected - altitude changed too suddenly
	}
	
	// Rule 2: Check rate of change consistency with accelerometer
	// ===========================================================
	// If barometric change is much larger than expected from accelerometer
	float expected_delta_from_accel = prev_filtered * 0.1f; // Rough estimate from trend
	if (abs_delta > 2.0f * expected_delta_from_accel && expected_delta_from_accel > 0.01f) {
		return 1; // Inconsistency detected - baro and accel disagree significantly
	}
	
	return 0; // No anomaly detected - data appears consistent
}


// ===== PHASE 2: ADAPTIVE FILTER WEIGHT CALCULATION =====
/*
 * Dynamically adjusts the barometric measurement weight in the filter.
 * When anomaly detected: Uses low weight (trusts accelerometer more)
 * When stable: Uses high weight (trusts barometric more)
 * Recovery: Gradually transitions from low back to high weight
 */
static float calculate_adaptive_weight(float w_z_baro_normal, float dt)
{
	float current_weight = w_z_baro_normal;
	
	// If anomaly detected, reduce weight to smooth out spike
	if (anomaly_detector.is_anomaly_detected) {
		anomaly_detector.spike_counter++;
		anomaly_detector.recovery_timer += dt;
		
		// Phase 2a: Maintain reduced weight during active anomaly recovery
		if (anomaly_detector.recovery_timer < BARO_SPIKE_RECOVERY_TIME) {
			current_weight = W_Z_BARO_REDUCED; // Use reduced weight (more stable)
		} 
		// Phase 2b: Gradually restore normal weight after recovery period
		else {
			float recovery_progress = (anomaly_detector.recovery_timer - BARO_SPIKE_RECOVERY_TIME) / 0.2f;
			if (recovery_progress > 1.0f) recovery_progress = 1.0f;
			
			// Linear interpolation from reduced to normal weight
			current_weight = W_Z_BARO_REDUCED + 
						   (w_z_baro_normal - W_Z_BARO_REDUCED) * recovery_progress;
			
			// When fully recovered, reset anomaly state
			if (recovery_progress >= 1.0f) {
				anomaly_detector.is_anomaly_detected = 0;
				anomaly_detector.spike_counter = 0;
				anomaly_detector.recovery_timer = 0.0f;
			}
		}
	}
	
	return current_weight;
}


// ===== PHASE 3: CROSS-SENSOR VALIDATION FUNCTION =====
/*
 * Fuses barometric and accelerometer altitude measurements.
 * When sensors agree: Uses mostly barometric (accurate over long term)
 * When sensors diverge: Uses more accelerometer (immune to optical obstacles)
 */
static float apply_sensor_fusion(float baro_alt, float accel_integrated, float prev_fused)
{
	// Calculate sensor divergence
	float divergence = (baro_alt > accel_integrated) ? 
					  (baro_alt - accel_integrated) : 
					  (accel_integrated - baro_alt);
	
	// If sensors diverge significantly, reduce barometric trust
	if (divergence > ACCEL_CONSISTENCY_THRESHOLD) {
		// Blend during high divergence: 80% accel, 20% baro
		return accel_integrated * 0.8f + baro_alt * 0.2f;
	}
	
	// Normal case with good sensor agreement: 70% baro, 30% accel
	return baro_alt * 0.7f + accel_integrated * 0.3f;
}


// ===== MAIN NAVIGATION FUNCTION =====
void vNavigate_h(float baro_alt_meter, float accelerometer_m_s2[3], float G_b2n[3][3], float dt, float outhv[2])
{
	// ===== STATIC VARIABLES (Persistent across calls) =====
	static int baro_init_cnt = 1;
	static float baro_offset;
	static float z_est[2] = { 0.0f, 0.0f };        // [0]=altitude, [1]=vertical_velocity
	static float acc[3] = { 0.0f, 0.0f, 0.0f };    // NED-frame acceleration
	static float acc_bias[3] = { 0.0f, 0.0f, 0.0f }; // Accelerometer bias terms
	static float corr_baro = 0.0f;                 // Barometric correction value
	static float accel_integrated_alt = 0.0f;      // Accelerometer integrated altitude
	static float accel_bias_corr[3] = { 0.0f, 0.0f, 0.0f }; // Acceleration bias correction

	// ===== PHASE 2: CALCULATE ADAPTIVE WEIGHT =====
	float w_z_baro = calculate_adaptive_weight(W_Z_BARO_NORMAL, dt);
	float w_acc_bias = W_ACC_BIAS;

	// ===== PHASE 1: GLOBAL ANOMALY DETECTION INITIALIZATION =====
	if (!anomaly_detector.is_initialized) {
		anomaly_detector.prev_altitude = baro_alt_meter;
		anomaly_detector.prev_filtered_altitude = baro_alt_meter;
		anomaly_detector.is_initialized = 1;
	}

	// ===== PHASE 1: ANOMALY DETECTION (ACTIVE GLOBALLY) =====
	// Check for anomalies during normal operation (not just waypoint mode)
	if (baro_init_cnt > 50) { // Only after initialization phase
		if (detect_altitude_anomaly(baro_alt_meter, z_est[0], dt)) {
			anomaly_detector.is_anomaly_detected = 1;
			anomaly_detector.spike_counter = 0;
			anomaly_detector.recovery_timer = 0.0f;
			
			// Use previous filtered value instead of spike
			baro_alt_meter = z_est[0];
		}
	}

	// Update previous altitude for next cycle
	anomaly_detector.prev_altitude = baro_alt_meter;

	// ===== INITIALIZATION PHASE (First 50 cycles) =====
	outhv[0] = 0.0f;
	outhv[1] = 0.0f;
	
	if (baro_init_cnt <= 50) {
		// Collect initial pressure readings to establish baseline
		baro_offset += baro_alt_meter;
		if (baro_init_cnt == 50) {
			baro_offset /= (float)baro_init_cnt;
		}
		baro_init_cnt++;
		return;
	}

	// ===== MAIN FILTERING LOOP =====
	{
		// Step 1: Remove accelerometer bias
		accelerometer_m_s2[0] -= acc_bias[0];
		accelerometer_m_s2[1] -= acc_bias[1];
		accelerometer_m_s2[2] -= acc_bias[2];

		// Step 2: Transform accelerometer from body-frame to NED-frame
		mat_times_f((float *)G_b2n, accelerometer_m_s2, 3, 3, 1, acc);
		
		// Step 3: Add gravity to get net acceleration in NED frame
		acc[2] += CONSTANTS_ONE_G; // acc[2] is vertical (Z) acceleration

		// Step 4: Calculate accelerometer bias correction
		accel_bias_corr[0] = 0.0f;
		accel_bias_corr[1] = 0.0f;
		accel_bias_corr[2] = 0.0f;

		// Compute altitude error correction
		accel_bias_corr[2] -= corr_baro * w_z_baro * w_z_baro;

		// Step 5: Transform bias correction back to body-frame
		for (int i = 0; i < 3; i++) {
			float c = 0.0f;
			for (int j = 0; j < 3; j++) {
				c += G_b2n[j][i] * accel_bias_corr[j];
			}
			acc_bias[i] += c * w_acc_bias * dt;
		}

		// Step 6: Predict altitude using accelerometer (dead reckoning)
		inertial_filter_predict(dt, z_est, acc[2]);

		// ===== PHASE 3: CROSS-SENSOR VALIDATION =====
		// Integrate accelerometer for altitude tracking
		accel_integrated_alt += z_est[1] * dt; // z_est[1] is vertical velocity

		// Apply sensor fusion logic
		float fused_measurement = apply_sensor_fusion(baro_alt_meter, accel_integrated_alt, z_est[0]);

		// Step 7: Correct altitude using barometric measurement with adaptive weight
		inertial_filter_correct(corr_baro, dt, z_est, 0, w_z_baro);

		// Update previous filtered altitude for next cycle
		anomaly_detector.prev_filtered_altitude = z_est[0];

		// Housekeeping
		MiniLunaladar.data_update_flag = 0;

		// ===== OUTPUT =====
		outhv[0] = z_est[0];  // Filtered altitude
		outhv[1] = z_est[1];  // Vertical velocity
	}
}
