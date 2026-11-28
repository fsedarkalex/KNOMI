#include <ESPAsyncWebServer.h>
#include <AsyncElegantOTA.h>
#include <ESPmDNS.h>
#include "esp_camera.h"
#include "camstate.h"
#include "camstream.h"
#include "knomi.h"

void initCamera(void);

static AsyncWebServer server(SERVER_PORT);

static const char * JPG_CONTENT_TYPE = "image/jpeg";

const char captive_html[] PROGMEM = R"rawliteral(<html>
<head>
<meta http-equiv="refresh" content="2;url=/" />
<title>For makers! By makers!</title>
</head>
<body>
You've successfully connected to the BTT KNOMI Screen. Click <a href="/">here</a> to go to the homepage.
</body>
</html>)rawliteral";

// This is a wrapper for a normal Async handler that allows the captive portal to intercept
// all requests regardless of their destination.
class CaptiveRequestHandler : public AsyncWebHandler {
public:
  CaptiveRequestHandler() {}
  virtual ~CaptiveRequestHandler() {}

  bool canHandle(AsyncWebServerRequest *request){
    //request->addInterestingHeader("ANY");
    return true;
  }

  void handleRequest(AsyncWebServerRequest *request) {
    request->send_P(200, "text/html", captive_html);
  }
};

// Serves one shared camera frame. Holds a reference on the frame until the response
// is destroyed (sent or aborted), so the capture task never overwrites it mid-send.
class SharedFrameResponse: public AsyncAbstractResponse {
    private:
        const camstream_frame_t *_frame;
        size_t _pos;
    public:
        SharedFrameResponse(const camstream_frame_t *frame): _frame(frame), _pos(0) {
            _code = 200;
            _contentType = JPG_CONTENT_TYPE;
            _contentLength = frame->len;
            _sendContentLength = true;
            _chunked = false;
        }
        ~SharedFrameResponse() {
            camstream_release(_frame);
        }
        bool _sourceValid() const override {
            return _frame != NULL;
        }
        size_t _fillBuffer(uint8_t *buf, size_t maxLen) override {
            size_t remaining = _frame->len - _pos;
            if (maxLen > remaining) maxLen = remaining;
            memcpy(buf, _frame->buf + _pos, maxLen);
            _pos += maxLen;
            return maxLen;
        }
};



// This function will populate variables on the main html index page.
// Variables include WiFi SSIDs/RSSIs and the current mode.
String knomi_html_processor(const String& var){
    String value = "";
    if (var == "wifi_list") {
        for (uint8_t i = 0; i < wifi_scan.count; i++) {
            value += R"rawliteral(<tr class="showpop" data-modal="modalOne"> <td class="ssid" >)rawliteral";
            value += wifi_scan.ssid[i];
            value += "</td> <td>";
            value += wifi_scan.rssi[i];
            value += "</td> <td>";
            value += wifi_scan.connected[i] ? "connected" : "";
            value += "</td> </tr>";
        }
    } else if (var == "ip") {
        String moonraker_ip = knomi_config.moonraker_ip;
        value = (moonraker_ip.isEmpty() ? "" : "value=") + moonraker_ip;
    } else if (var == "port") {
        String port = knomi_config.moonraker_port;
        value = port.isEmpty() ? "" : "value=" + port;
    } else if (var == "tool") {
        String tool = knomi_config.moonraker_tool;
        value = tool.isEmpty() ? "" : "value=" + tool;
    } else if (var == "ap_ssid") {
        String ap_ssid = knomi_config.ap_ssid;
        value = (ap_ssid.isEmpty() ? "" : "value=") + ap_ssid;
    } else if (var == "ap_password") {
        String ap_pwd = knomi_config.ap_pwd;
        value = (ap_pwd.isEmpty() ? "" : "value=") + ap_pwd;
    } else if (var == "hostname") {
        String hostname = knomi_config.hostname;
        value = hostname.isEmpty() ? "" : "value=" + hostname;
    } else if (var == "camstate") {
        if (cam_error == ESP_OK) {
            sensor_id_t id = {};
            id.PID = cam_pid;
            camera_sensor_info_t *info = esp_camera_sensor_get_info(&id);
            value = info ? String("OK (") + info->name + ")" : String("OK");
        } else if (cam_error == ESP_ERR_NOT_FOUND) {
            value = "Not found";
        } else {
            char buf[16];
            sprintf(buf, "Error 0x%x", cam_error);
            value = buf;
        }
    } else if (var == "camavailable") {
        value = (cam_error == ESP_OK ? "true" : "false");
    } else  if (var == knomi_config.mode) {
        value = "selected";
    } else  if (var == "camres") {
        value = knomi_config.cam_res;
    } else  if (var.length() == 8 && var.substring(0, 7) == "cr_sel_" && var.substring(7, 8) == knomi_config.cam_res) {
        value = "selected";
    } else  if (var.length() == 8 && var.substring(0, 7) == "cq_sel_" && var.substring(7, 8) == knomi_config.cam_quality) {
        value = "selected";
    } else  if (var.length() == 9 && var.substring(0, 7) == "cq_sel_" && var.substring(7, 9) == knomi_config.cam_quality) {
        value = "selected";
    }
    return value;    // Could just be something between two normal $ signs in the HTML...
}

/*
 * mDNS
 * OTA
 */
#include "favicon.h"
#include "index_html.h"
typedef struct {
    const char * name;
    char * value;
    uint8_t v_len;
    uint16_t require;
} web_post_info_t;

web_post_info_t web_post_info[] = {
    {
        .name = "ssid",
        .value = knomi_config.sta_ssid,
        .v_len = sizeof(knomi_config.sta_ssid),
        .require = WEB_POST_WIFI_CONFIG_STA,
    },
    {
        .name = "password",
        .value = knomi_config.sta_pwd,
        .v_len = sizeof(knomi_config.sta_pwd),
        .require = WEB_POST_WIFI_CONFIG_STA,
    },
    {
        .name = "mode",
        .value = knomi_config.mode,
        .v_len = sizeof(knomi_config.mode),
        .require = WEB_POST_WIFI_CONFIG_MODE,
    },
    {
        .name = "ap_ssid",
        .value = knomi_config.ap_ssid,
        .v_len = sizeof(knomi_config.ap_ssid),
        .require = WEB_POST_WIFI_CONFIG_AP,
    },
    {
        .name = "ap_password",
        .value = knomi_config.ap_pwd,
        .v_len = sizeof(knomi_config.ap_pwd),
        .require = WEB_POST_WIFI_CONFIG_AP,
    },
    {
        .name = "hostname",
        .value = knomi_config.hostname,
        .v_len = sizeof(knomi_config.hostname),
        .require = WEB_POST_LOCAL_HOSTNAME,
    },
    {
        .name = "ip",
        .value = knomi_config.moonraker_ip,
        .v_len = sizeof(knomi_config.moonraker_ip),
        .require = WEB_POST_MOONRAKER,
    },
    {
        .name = "port",
        .value = knomi_config.moonraker_port,
        .v_len = sizeof(knomi_config.moonraker_port),
        .require = WEB_POST_MOONRAKER,
    },
    {
        .name = "tool",
        .value = knomi_config.moonraker_tool,
        .v_len = sizeof(knomi_config.moonraker_tool),
        .require = WEB_POST_MOONRAKER,
    },
    {
        .name = "camres",
        .value = knomi_config.cam_res,
        .v_len = sizeof(knomi_config.cam_res),
        .require = WEB_POST_CAMERA,
    },
    {
        .name = "camqual",
        .value = knomi_config.cam_quality,
        .v_len = sizeof(knomi_config.cam_quality),
        .require = WEB_POST_CAMERA,
    },
    {
        .name = "refresh",
        .value = NULL,
        .v_len = 0,
        .require = WEB_POST_WIFI_REFRESH,
    },
    {
        .name = "restart",
        .value = NULL,
        .v_len = 0,
        .require = WEB_POST_RESTART,
    },
    {
        .name = "factoryReset",
        .value = NULL,
        .v_len = 0,
        .require = WEB_POST_RESET,
    },
};

static AsyncWebServerRequest * wifi_refresh_request = NULL;
void webserver_wifi_refresh_callback(void) {
    if (wifi_refresh_request == NULL) return;
    wifi_refresh_request->send_P(200, "text/html", index_html, knomi_html_processor);
    wifi_refresh_request = NULL;
}

static void sendCamError(AsyncWebServerRequest *request) {
    char buf[80];
    sprintf(buf, "Camera module is not connected or defective. Error Code: 0x%x", cam_error);
    request->send(503, "text/plain", buf);
}

// The MJPEG stream is served by the dedicated stream server (camstream.cpp), which
// handles multiple clients without them throttling each other. Redirect there so
// existing URLs (http://knomi/cam/stream) keep working.
void streamJpg(AsyncWebServerRequest *request){
    if (cam_error != ESP_OK) {
        sendCamError(request);
        return;
    }
    String url = "http://" + request->client()->localIP().toString() + ":" + String(CAMSTREAM_PORT) + "/stream";
    char sep = '?';
    for (int i = 0; i < request->params(); i++) {
        AsyncWebParameter *p = request->getParam(i);
        if (p->isPost() || p->isFile()) continue;
        url += sep + p->name() + "=" + p->value();
        sep = '&';
    }
    AsyncWebServerResponse *response = request->beginResponse(302);
    response->addHeader("Location", url);
    response->addHeader("Access-Control-Allow-Origin", "*");
    response->addHeader("Cache-Control", "no-cache");
    request->send(response);
}

void camframeJpg(AsyncWebServerRequest *request){
    if (cam_error != ESP_OK) {
        sendCamError(request);
        return;
    }
    const camstream_frame_t *frame = camstream_acquire_fresh(200, 2000);
    if (frame == NULL) {
        request->send(503, "text/plain", "No camera frame available");
        return;
    }
    SharedFrameResponse *response = new SharedFrameResponse(frame);
    response->addHeader("Access-Control-Allow-Origin", "*");
    response->addHeader("Cache-Control", "no-cache, no-store, must-revalidate");
    request->send(response);
}

void webserver_setup(void) {

    if(!MDNS.begin(knomi_config.hostname)) {
        Serial.println("Error starting mDNS");
    } else {
        Serial.println("mDNS start ok!");
    }
    AsyncElegantOTA.begin(&server);

    server.on("/favicon.ico", HTTP_GET, [](AsyncWebServerRequest *request){
        AsyncWebServerResponse *response = request->beginResponse_P(200, "image/x-icon", btt_logo_only_ico, sizeof(btt_logo_only_ico));
        request->send(response);
    });

    server.on("/", HTTP_GET, [](AsyncWebServerRequest *request){
        request->send_P(200, "text/html", index_html, knomi_html_processor);
    });

    server.on("/", HTTP_POST, [](AsyncWebServerRequest *request){
        uint16_t post_require = WEB_POST_NULL;
        int paramsNr = request->params();
        for (int i = 0; i < paramsNr; i++) {
            AsyncWebParameter* p = request->getParam(i);
            Serial.printf("name: %s\r\n", p->name().c_str());
            Serial.printf("value: %s\r\n", p->value().c_str());

            for (uint8_t i = 0; i < ACOUNT(web_post_info); i++) {
                if (strcmp(web_post_info[i].name, p->name().c_str()) == 0) {
                    if (web_post_info[i].value == NULL) {
                        post_require |= web_post_info[i].require;
                        break;
                    }
                    if (strcmp(web_post_info[i].value, p->value().c_str()) != 0) {
                        post_require |= web_post_info[i].require;
                        strlcpy(web_post_info[i].value, p->value().c_str(), web_post_info[i].v_len);
                    }
                    break;
                }
            }
        }
        if ((post_require & WEB_POST_WIFI_CONFIG_STA)) {
            if (strcmp(knomi_config.mode, "ap") == 0) {
                strlcpy(knomi_config.mode, "sta", sizeof(knomi_config.mode));
                post_require |= WEB_POST_WIFI_CONFIG_MODE;
            }
            knomi_config.sta_auth = wifi_get_ahth_mode_from_scanned_list();
        }

        knomi_config_require_change(post_require);

        if (post_require & WEB_POST_WIFI_CONFIG_STA) {
            String sta_ssid = knomi_config.sta_ssid;
            String sta_pwd = knomi_config.sta_pwd;
            request->send(200, "text/html", "SSID: " + sta_ssid + "<br>PWD: " + sta_pwd + \
                    "<br>The BTT KNOMI will now attempt to connect to the specified network.<br>If it fails after 15s then this access point will be re-launched and you can connect to it to try again. <br><a href=\"/\">Return to Home Page</a>");
        } else if (post_require & WEB_POST_CAMERA){
            // camera is re-initialized by wifi_config_loop (wifi task), not in the async_tcp task
            request->send(200, "text/html", "Camera configuration has been modified. If there are any issues, please restart knomi. <br><a href=\"/\">Return to Home Page</a>");
        } else if (post_require & WEB_POST_LOCAL_HOSTNAME){
            request->send(200, "text/html", "The hostname needs to be restarted before it takes effect.<br>Please return to the home page and manually restart. <br><a href=\"/\">Return to Home Page</a>");
        } else if (post_require & WEB_POST_RESTART){
            request->send(200, "text/html", "KNOMI is restarting, please wait for the restart to complete and re-establish the connection. <br><a href=\"/\">Return to Home Page</a>");
        } else if (post_require & WEB_POST_RESET){
            request->send(200, "text/html", "KNOMI is restored to factory, please wait for the reset to complete and re-establish the connection. <br><a href=\"/\">Return to Home Page</a>");
        } else if (post_require & WEB_POST_WIFI_REFRESH) {
            wifi_refresh_request = request;
            wifi_scan_refresh_set_callback(webserver_wifi_refresh_callback);
        } else {
            request->send_P(200, "text/html", index_html, knomi_html_processor);
        }
    });
    server.on("/cam/stream", HTTP_GET, streamJpg);
    server.on("/cam/snapshot", HTTP_GET, camframeJpg);
    server.addHandler(new CaptiveRequestHandler()).setFilter(ON_AP_FILTER);
    server.begin();
}
