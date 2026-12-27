/*
 Name:		Arduino_OBS_Live_Notification.ino
 Created:	12.11.2021 22:11:42
 Author:	Samuel Nitzsche
*/
#include <time.h>
#include <string>
#include <WiFi.h>
#include <SPIFFS.h>
#include <Update.h>
#include <Arduino.h>
#include <ESPmDNS.h>
#include <Arduino_JSON.h>
#include <Adafruit_NeoPixel.h>
#include <ESPAsyncWebServer.h>
#include <ElegantOTA.h>
#include "ObsClient.h"

#if !__has_include("secrets.h")
#error "Please copy include/secrets.example.h to include/secrets.h and enter your WiFi data"
#endif
#include "secrets.h"

#define PIN_LED 12
#define NUM_LEDS 158

// The device is reachable at http://<HOSTNAME>.local
#define HOSTNAME "twitch-led-schild"
#define WIFI_CONNECT_TIMEOUT 20000
#define WIFI_RETRY_INTERVAL 30000

// German time zone including daylight saving time
#define TIMEZONE "CET-1CEST,M3.5.0,M10.5.0/3"
#define NTP_SERVER "pool.ntp.org"

// Default port of obs-websocket 5.x, default port of 4.x and a custom port
const uint16_t OBS_PORTS[] = {4455, 4444, 4446};

#define LOG_SIZE 32768

#define SETTINGS_FILE "/settings.json"
#define SETTINGS_TEMP_FILE "/settings.tmp"
#define SETTINGS_MAX_SIZE 1024
#define SETTINGS_DEFAULT "{\"streamingColor\":\"#ff0080\",\"recordingColor\":\"#0095ff\",\"brightnessIndex\":20,\"manualControl\":false,\"manualColor\":\"#0077ff\",\"useShutOffTime\":true,\"shutOffTime\":{\"hour\":1,\"minute\":0}}"

// Reports the status of OBS
ObsClient obs;
// Create AsyncWebServer object on port 80
AsyncWebServer server(80);

struct Settings
{
	uint32_t streamingColor;
	uint32_t recordingColor;
	uint32_t manualColor;
	uint8_t brightness;
	bool manualControl;
	bool useShutOffTime;
	int shutOffTime; // hour * 100 + minute
};

// The web server runs in its own task. Everything the web server and loop() share
// (settings, LED state, pixels) must only be accessed while holding stateMutex.
SemaphoreHandle_t stateMutex;
SemaphoreHandle_t logMutex;

struct StateLock
{
	StateLock() { xSemaphoreTakeRecursive(stateMutex, portMAX_DELAY); }
	~StateLock() { xSemaphoreGiveRecursive(stateMutex); }
};

Settings settings;
String settingsJson;

Adafruit_NeoPixel pixels(NUM_LEDS, PIN_LED, NEO_GRB + NEO_KHZ800);

bool ledTimeSwitch = false;
bool currentlyStreaming = false;
bool currentlyRecording = false;
char logArray[LOG_SIZE];
size_t logPointer = 0;
bool logWrapped = false;
volatile bool rebootRequested = false;
bool mdnsStarted = false;

// Function declaration
void checkShutOffTime();
bool getLocalTimeInfo(struct tm &info);
bool isRealtimeBetween(int start, int end);
bool parseColor(const char *hexColor, uint32_t &color);
bool parseSettings(const String &json, Settings &result);
bool applySettings(const String &json);
bool saveSettings(const String &json);
void loadAllSettings();
void startMdns();
void ledUpdate();
void ledFill(uint32_t color);
void obsStatusChanged(bool streaming, bool recording);
void obsLog(const String &message);
void logPrint(String str, bool addTime = true);
void logPrintln();
void logPrintln(String str, bool addTime = true);
void logStringAndSerialPrint(String str, bool addTime = true);
size_t readLog(uint8_t *buffer, size_t maxLen, size_t start, size_t length, size_t index);

// Function definition
void setup()
{
	stateMutex = xSemaphoreCreateRecursiveMutex();
	logMutex = xSemaphoreCreateMutex();

	pixels.begin(); // INITIALIZE NeoPixel strip object (REQUIRED)
	pixels.clear();
	pixels.show();

	// Start Serial Connection
	Serial.begin(115200);
	delay(1000);

	// Initialize SPIFFS
	if (!SPIFFS.begin(true))
	{
		logPrintln("An Error has occurred while mounting SPIFFS");
		// Continue anyway, so that the LEDs and the OTA update still work
	}

	loadAllSettings();
	ledUpdate();

	// Start connecting to a WiFi network
	logPrint("[WiFi] Connecting to ");
	logPrint(WIFI_SSID, false);

	WiFi.setHostname(HOSTNAME);
	WiFi.mode(WIFI_STA);
	WiFi.setAutoReconnect(true);
	WiFi.setSleep(false); // Power saving makes the web interface and mDNS unreliable
	WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

	// Do not wait forever, loop() keeps trying to connect
	unsigned long connectStart = millis();
	while (WiFi.status() != WL_CONNECTED && millis() - connectStart < WIFI_CONNECT_TIMEOUT)
	{
		delay(500);
		logPrint(".", false);
	}
	logPrintln();

	if (WiFi.status() == WL_CONNECTED)
	{
		logPrintln("[WiFi] Connected");
		logPrintln("[WiFi] IP address: " + WiFi.localIP().toString());
	}
	else
	{
		logPrintln("[WiFi] Not connected yet, trying again in the background");
	}

	// Synchronizes the time in the background
	configTzTime(TIMEZONE, NTP_SERVER);

	// Route for root / web page
	server.on("/", HTTP_GET, [](AsyncWebServerRequest *request)
			  { request->send(SPIFFS, "/index.html", String(), false); });
	server.on("/getSettings", HTTP_GET, [](AsyncWebServerRequest *request)
			  {
		logPrintln("[WebsiteUI] Request");
		StateLock lock;
		request->send(200, "application/json", settingsJson); });
	server.on(
		"/postSettings", HTTP_POST, [](AsyncWebServerRequest *request)
		{
			// Called after the body has been received completely
			if (request->contentLength() > SETTINGS_MAX_SIZE)
			{
				request->send(413);
				return;
			}
			if (request->_tempObject == NULL)
			{
				request->send(400);
				return;
			}

			String postContent = (const char *)request->_tempObject;
			if (!applySettings(postContent))
			{
				logPrintln("[WebsiteUI] Invalid settings rejected");
				request->send(400);
				return;
			}
			logPrintln("[WebsiteUI] Saving settings: " + postContent);
			request->send(saveSettings(postContent) ? 200 : 500);
		},
		nullptr,
		[](AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total)
		{
			// The body can arrive in several parts
			if (total > SETTINGS_MAX_SIZE)
			{
				return;
			}
			if (index == 0 && request->_tempObject == NULL)
			{
				// Is freed by the web server together with the request
				request->_tempObject = calloc(total + 1, 1);
			}
			if (request->_tempObject != NULL && index + len <= total)
			{
				memcpy((char *)request->_tempObject + index, data, len);
			}
		});

	// Route to load style CSS file
	server.on("/style.css", HTTP_GET, [](AsyncWebServerRequest *request)
			  { request->send(SPIFFS, "/style.css", "text/css"); });
	// Route to load Twtich-Settings SVG file
	server.on("/Twtich-Settings.svg", HTTP_GET, [](AsyncWebServerRequest *request)
			  { request->send(SPIFFS, "/Twtich-Settings.svg", "image/svg+xml"); });
	// Route to load Twitch-Logo SVG file
	server.on("/Twtich-Logo.svg", HTTP_GET, [](AsyncWebServerRequest *request)
			  { request->send(SPIFFS, "/Twtich-Logo.svg", "image/svg+xml"); });
	// Route to load coloris CSS file
	server.on("/coloris.css", HTTP_GET, [](AsyncWebServerRequest *request)
			  { request->send(SPIFFS, "/coloris.css", "text/css"); });

	// Route to load timepicker javascript
	server.on("/timepicker-ui.js", HTTP_GET, [](AsyncWebServerRequest *request)
			  { request->send(SPIFFS, "/timepicker-ui.js", "text/javascript"); });
	// Route to load coloris javascript
	server.on("/coloris.js", HTTP_GET, [](AsyncWebServerRequest *request)
			  { request->send(SPIFFS, "/coloris.js", "text/javascript"); });
	// Route to load index javascript file
	server.on("/index.js", HTTP_GET, [](AsyncWebServerRequest *request)
			  { request->send(SPIFFS, "/index.js", "text/javascript"); });

	// Route to load the logs
	server.on("/log", HTTP_GET, [](AsyncWebServerRequest *request)
			  {
		xSemaphoreTake(logMutex, portMAX_DELAY);
		size_t start = logWrapped ? logPointer : 0;
		size_t length = logWrapped ? LOG_SIZE : logPointer;
		xSemaphoreGive(logMutex);
		// Send in chunks, a copy of the whole log would not reliably fit into the RAM
		request->send(request->beginChunkedResponse("text/plain", [start, length](uint8_t *buffer, size_t maxLen, size_t index) -> size_t
													{ return readLog(buffer, maxLen, start, length, index); })); });
	// Route to get the free Heap
	server.on("/stats", HTTP_GET, [](AsyncWebServerRequest *request)
			  { request->send(200, "text/plain", "Free Heap" + String(ESP.getFreeHeap())); });
	// Route to Reboot ESP
	server.on("/reboot", HTTP_GET, [](AsyncWebServerRequest *request)
			  { request->send(200, "text/plain", "Rebooting now...");  logPrintln("Rebooting..."); rebootRequested = true; });

	// Start ElegantOTAs
	ElegantOTA.begin(&server);

	// Start server
	server.begin();

	obs.begin(OBS_HOST, OBS_PORTS, sizeof(OBS_PORTS) / sizeof(OBS_PORTS[0]), OBS_PASSWORD, obsStatusChanged, obsLog);
}

unsigned long previousMillisWiFi = 0;
unsigned long previousMillisOffTime = 0;
void loop()
{
	if (rebootRequested)
	{
		delay(500); // Give the web server time to send the response
		ESP.restart();
	}

	ElegantOTA.loop();
	obs.loop();

	unsigned long currentMillis = millis();
	if (WiFi.status() == WL_CONNECTED)
	{
		previousMillisWiFi = currentMillis;
		if (!mdnsStarted)
		{
			startMdns();
		}
	}
	// if WiFi is down, try reconnecting
	else if (currentMillis - previousMillisWiFi >= WIFI_RETRY_INTERVAL)
	{
		logPrintln("[WiFi] Reconnecting to WiFi...");
		WiFi.disconnect();
		WiFi.reconnect();
		previousMillisWiFi = currentMillis;
	}

	if (currentMillis - previousMillisOffTime >= 1000)
	{
		checkShutOffTime();
		previousMillisOffTime = currentMillis;
	}

	delay(100);
}

unsigned long previousMillisMdns = 0;
void startMdns()
{
	// Only retry every 10 seconds if it has failed
	if (previousMillisMdns != 0 && millis() - previousMillisMdns < 10000)
	{
		return;
	}
	previousMillisMdns = millis();

	if (MDNS.begin(HOSTNAME))
	{
		MDNS.addService("http", "tcp", 80);
		mdnsStarted = true;
		logPrintln("[mDNS] Reachable at http://" HOSTNAME ".local (" + WiFi.localIP().toString() + ")");
	}
	else
	{
		logPrintln("[mDNS] Could not be started");
	}
}

bool tempLedTimeSwitch = false;
void checkShutOffTime()
{
	StateLock lock;
	ledTimeSwitch = settings.useShutOffTime && isRealtimeBetween(settings.shutOffTime, 600);

	// To prevent too many updates on the LEDs
	if (ledTimeSwitch != tempLedTimeSwitch)
	{
		logPrintln("[Shutoff Time] Updateing LED from Time");
		tempLedTimeSwitch = ledTimeSwitch;
		ledUpdate();
	}
}

// Returns false as long as the time has not been synchronized
bool getLocalTimeInfo(struct tm &info)
{
	time_t now = time(NULL);
	localtime_r(&now, &info);
	return info.tm_year >= 2020 - 1900;
}

bool isRealtimeBetween(int start, int end)
{
	struct tm info;
	if (!getLocalTimeInfo(info))
	{
		return false;
	}
	int realtime = info.tm_hour * 100 + info.tm_min;

	if ((realtime >= start && realtime < end) || (start > end && (realtime >= start || realtime < end)))
	{
		return true;
	}
	else
	{
		return false;
	}
}

// Accepts #RRGGBB and #RRGGBBAA (alpha is ignored)
bool parseColor(const char *hexColor, uint32_t &color)
{
	if (hexColor == NULL)
	{
		return false;
	}
	if (hexColor[0] == '#')
	{
		hexColor++;
	}

	size_t length = strlen(hexColor);
	if ((length != 6 && length != 8) || strspn(hexColor, "0123456789abcdefABCDEF") != length)
	{
		return false;
	}

	uint32_t value = strtoul(hexColor, NULL, 16);
	color = length == 8 ? value >> 8 : value;
	return true;
}

bool parseSettings(const String &json, Settings &result)
{
	JSONVar parsed = JSON.parse(json);
	if (JSON.typeof(parsed) != "object" ||
		JSON.typeof(parsed["streamingColor"]) != "string" ||
		JSON.typeof(parsed["recordingColor"]) != "string" ||
		JSON.typeof(parsed["manualColor"]) != "string" ||
		JSON.typeof(parsed["brightnessIndex"]) != "number" ||
		JSON.typeof(parsed["manualControl"]) != "boolean" ||
		JSON.typeof(parsed["useShutOffTime"]) != "boolean" ||
		JSON.typeof(parsed["shutOffTime"]) != "object" ||
		JSON.typeof(parsed["shutOffTime"]["hour"]) != "number" ||
		JSON.typeof(parsed["shutOffTime"]["minute"]) != "number")
	{
		return false;
	}

	if (!parseColor((const char *)parsed["streamingColor"], result.streamingColor) ||
		!parseColor((const char *)parsed["recordingColor"], result.recordingColor) ||
		!parseColor((const char *)parsed["manualColor"], result.manualColor))
	{
		return false;
	}

	int brightness = (int)parsed["brightnessIndex"];
	int hour = (int)parsed["shutOffTime"]["hour"];
	int minute = (int)parsed["shutOffTime"]["minute"];
	if (brightness < 0 || brightness > 255 || hour < 0 || hour > 23 || minute < 0 || minute > 59)
	{
		return false;
	}

	result.brightness = brightness;
	result.manualControl = (bool)parsed["manualControl"];
	result.useShutOffTime = (bool)parsed["useShutOffTime"];
	result.shutOffTime = hour * 100 + minute;
	return true;
}

// Changes nothing if the settings are invalid
bool applySettings(const String &json)
{
	Settings newSettings;
	if (!parseSettings(json, newSettings))
	{
		return false;
	}

	StateLock lock;
	settings = newSettings;
	settingsJson = json;
	checkShutOffTime();
	ledUpdate();
	return true;
}

// Write to a temporary file first, so that a power loss can not destroy the settings
bool saveSettings(const String &json)
{
	File file = SPIFFS.open(SETTINGS_TEMP_FILE, "w");
	if (!file)
	{
		logPrintln("[Settings] Could not open file for writing");
		return false;
	}
	size_t written = file.print(json);
	file.close();
	if (written != json.length())
	{
		logPrintln("[Settings] Could not write file");
		return false;
	}

	SPIFFS.remove(SETTINGS_FILE);
	if (!SPIFFS.rename(SETTINGS_TEMP_FILE, SETTINGS_FILE))
	{
		logPrintln("[Settings] Could not replace file");
		return false;
	}
	return true;
}

void loadAllSettings()
{
	// The temporary file only matters if the power was lost while saving
	const char *paths[] = {SETTINGS_FILE, SETTINGS_TEMP_FILE};
	for (const char *path : paths)
	{
		if (!SPIFFS.exists(path))
		{
			continue;
		}
		File file = SPIFFS.open(path, "r");
		String json = file.readString();
		file.close();
		if (applySettings(json))
		{
			logPrintln("[Settings] " + json);
			return;
		}
	}

	logPrintln("[Settings] No valid settings found, using defaults");
	applySettings(SETTINGS_DEFAULT);
}

void ledUpdate()
{
	StateLock lock;
	uint32_t color = 0;

	if (settings.manualControl)
	{
		color = settings.manualColor;
	}
	else if (ledTimeSwitch)
	{
		color = 0;
	}
	else if (currentlyStreaming)
	{
		color = settings.streamingColor;
	}
	else if (currentlyRecording)
	{
		color = settings.recordingColor;
	}

	ledFill(color);
}

void ledFill(uint32_t color)
{
	pixels.setBrightness(settings.brightness);
	pixels.fill(color);
	pixels.show();
}

void obsStatusChanged(bool streaming, bool recording)
{
	StateLock lock;
	currentlyStreaming = streaming;
	currentlyRecording = recording;
	ledUpdate();
}

void obsLog(const String &message)
{
	logPrintln(message);
}

void logPrint(String str, bool addTime)
{
	logStringAndSerialPrint(str, addTime);
}

void logPrintln()
{
	logStringAndSerialPrint("\n", false);
}

void logPrintln(String str, bool addTime)
{
	logStringAndSerialPrint(str + "\n", addTime);
}

void logStringAndSerialPrint(String str, bool addTime)
{
	String tempString;
	if (addTime)
	{
		char timeString[9] = "--:--:--";
		struct tm info;
		if (getLocalTimeInfo(info))
		{
			strftime(timeString, sizeof(timeString), "%H:%M:%S", &info);
		}
		tempString = String(timeString) + " | " + str;
	}
	else
	{
		tempString = str;
	}

	xSemaphoreTake(logMutex, portMAX_DELAY);
	for (size_t i = 0; i < tempString.length(); i++)
	{
		logArray[logPointer] = tempString[i];
		logPointer = (logPointer + 1) % LOG_SIZE;
		if (logPointer == 0)
		{
			logWrapped = true;
		}
	}
	xSemaphoreGive(logMutex);

	Serial.print(tempString);
}

// Copies the next part of the log, returns 0 at the end
size_t readLog(uint8_t *buffer, size_t maxLen, size_t start, size_t length, size_t index)
{
	size_t count = 0;
	xSemaphoreTake(logMutex, portMAX_DELAY);
	while (count < maxLen && index + count < length)
	{
		buffer[count] = logArray[(start + index + count) % LOG_SIZE];
		count++;
	}
	xSemaphoreGive(logMutex);
	return count;
}
