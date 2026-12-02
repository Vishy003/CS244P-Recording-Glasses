#pragma once
// Copy to device_secrets.h and fill locally, or use scripts/prepare_firmware.py --xiao.
// These empty defaults permit a USB-only real-sensor test. No anonymous MQTT.
static const char WIFI_SSID[] = "";
static const char WIFI_PASSWORD[] = "";
static const char MQTT_HOST[] = "";
static const char MQTT_PASSWORD[] = "";
static const char MQTT_CA[] = "";
// Multi-network (xiao_glasses): the board joins whichever listed network is in range.
// An empty MQTT_HOSTS entry means "find the laptop by MQTT_SERVER_MDNS_NAME".
static const char MQTT_SERVER_MDNS_NAME[] = "";
static const char MQTT_CERT_NAME[] = "group18-mqtt";
static const int WIFI_COUNT = 0;
static const char* const WIFI_SSIDS[] = {""};
static const char* const WIFI_PASSWORDS[] = {""};
static const char* const MQTT_HOSTS[] = {""};
