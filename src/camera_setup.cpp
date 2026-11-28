#include "esp_camera.h"
#include "camstate.h"
#include "camstream.h"
#include "knomi.h"

esp_err_t cam_error = 0;
uint16_t cam_pid = 0;

// XCLK used for sensor detection: within spec for all supported sensors (OV3660 max ~27MHz)
#define CAM_XCLK_SAFE_HZ  20000000
// OV2640 runs fine at 40MHz on the ESP32-S3, which allows higher frame rates
#define CAM_XCLK_FAST_HZ  40000000

static esp_err_t initCameraWithXclk(camera_config_t *config, int xclk_hz) {
     config->xclk_freq_hz = xclk_hz;
     esp_camera_deinit();
     return esp_camera_init(config);
}

void initCamera(void){
     // Camera module (OV2640 or OV3660, detected automatically)
     camera_config_t config = {}; // zero-init: unset fields (e.g. sccb_i2c_port) must not be stack garbage
     config.ledc_channel = LEDC_CHANNEL_0;
     config.ledc_timer = LEDC_TIMER_0;
     config.pin_d0 = Y2_GPIO_NUM;
     config.pin_d1 = Y3_GPIO_NUM;
     config.pin_d2 = Y4_GPIO_NUM;
     config.pin_d3 = Y5_GPIO_NUM;
     config.pin_d4 = Y6_GPIO_NUM;
     config.pin_d5 = Y7_GPIO_NUM;
     config.pin_d6 = Y8_GPIO_NUM;
     config.pin_d7 = Y9_GPIO_NUM;
     config.pin_xclk = XCLK_GPIO_NUM;
     config.pin_pclk = PCLK_GPIO_NUM;
     config.pin_vsync = VSYNC_GPIO_NUM;
     config.pin_href = HREF_GPIO_NUM;
     config.pin_sccb_sda = SIOD_GPIO_NUM;
     config.pin_sccb_scl = SIOC_GPIO_NUM;
     config.pin_pwdn = PWDN_GPIO_NUM;
     config.pin_reset = RESET_GPIO_NUM;
     config.pixel_format = PIXFORMAT_JPEG;
     // Always hand out the most recent frame instead of stale buffered ones
     config.grab_mode = CAMERA_GRAB_LATEST;
   
     if (psramFound()) {
       short camres = atoi(knomi_config.cam_res);
       short camquality = atoi(knomi_config.cam_quality);
       config.frame_size = (framesize_t)(FRAMESIZE_240X240 + (camres > 0 ? (camres < 9 ? camres : 2) : 2));
       config.jpeg_quality = (camquality >= 0 ? (camquality <= 63 ? camquality : 15) : 15);
       config.fb_count = 2;
       config.fb_location = CAMERA_FB_IN_PSRAM;
     } else {
       //without PSRam we likely wouldn't have that much RAM to handle higher resolutions
       config.frame_size = FRAMESIZE_QVGA ;
       config.jpeg_quality = 15;
       config.fb_count = 2;
       config.fb_location = CAMERA_FB_IN_DRAM;
     }
     // Camera init - locked so the capture task never touches a camera being re-initialized
     camstream_camera_lock();
     // Detect the sensor at a clock every supported sensor can handle, then switch
     // to the faster clock if the sensor supports it.
     cam_pid = 0;
     esp_err_t err = initCameraWithXclk(&config, CAM_XCLK_SAFE_HZ);
     if (err == ESP_OK) {
       sensor_t *sensor = esp_camera_sensor_get();
       cam_pid = sensor ? sensor->id.PID : 0;
       camera_sensor_info_t *info = sensor ? esp_camera_sensor_get_info(&sensor->id) : NULL;
       Serial.printf("Camera sensor detected: %s (PID 0x%x)\r\n", info ? info->name : "unknown", cam_pid);
       if (cam_pid == OV2640_PID) {
         err = initCameraWithXclk(&config, CAM_XCLK_FAST_HZ);
         if (err != ESP_OK) {
           Serial.printf("Camera init at %d Hz failed (0x%x), falling back to %d Hz\r\n", CAM_XCLK_FAST_HZ, err, CAM_XCLK_SAFE_HZ);
           err = initCameraWithXclk(&config, CAM_XCLK_SAFE_HZ);
         }
       }
     }
     if (err != ESP_OK) {
       Serial.printf("Camera init failed with error 0x%x", err);
       cam_error = err;
       //ESP.restart();
       //If camera is broken, we don't want the firmware to reset all the time. Instead we send a 503 status code on camera stream access
     } else {
       cam_error = 0;
     }
     camstream_camera_unlock();
}



