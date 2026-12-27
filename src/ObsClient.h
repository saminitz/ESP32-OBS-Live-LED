#pragma once
#include <Arduino.h>
#include <Arduino_JSON.h>
#include <WebSocketsClient.h>

// Reports the streaming and recording status of OBS.
// Supports obs-websocket 4.x and 5.x, the version is detected after connecting:
// 5.x servers immediately send a "Hello" message, 4.x servers wait for a request.
class ObsClient : private WebSocketsClient
{
public:
	typedef void (*StatusCallback)(bool streaming, bool recording);
	typedef void (*LogCallback)(const String &message);

	// The ports are tried one after another until OBS answers
	void begin(const char *host, const uint16_t *ports, size_t portCount, const char *password,
			   StatusCallback onStatus, LogCallback onLog);
	void loop();

private:
	enum State
	{
		DISCONNECTED,
		DETECTING,
		AUTHENTICATING,
		READY_V4,
		READY_V5
	};

	const uint16_t *ports;
	size_t portCount;
	size_t portIndex = 0;
	bool keepPort = false;
	String password;
	StatusCallback onStatus;
	LogCallback onLog;

	State state = DISCONNECTED;
	unsigned long connectedAt = 0;
	unsigned long lastPoll = 0;
	bool disconnectRequested = false;
	bool streaming = false;
	bool recording = false;

	void handleEvent(WStype_t type, uint8_t *payload, size_t length);
	void handleV4(JSONVar &json);
	void handleV4Event(const String &type);
	void handleV5(JSONVar &json);
	void handleV5Event(JSONVar &data);
	void setReady(State readyState);
	void requestStatus();
	void setStatus(bool newStreaming, bool newRecording);
	void send(String message);
	String createAuthentication(const char *salt, const char *challenge);
};
