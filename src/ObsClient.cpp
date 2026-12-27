#include "ObsClient.h"
#include <base64.h>
#include <mbedtls/sha256.h>

#define RECONNECT_INTERVAL 3000
#define HELLO_TIMEOUT 2000
#define POLL_INTERVAL 5000

// Event subscriptions of obs-websocket 5.x
#define SUBSCRIPTION_GENERAL 1
#define SUBSCRIPTION_OUTPUTS 64

static String toString(const JSONVar &value)
{
	const char *text = (const char *)value;
	return text == NULL ? String("") : String(text);
}

void ObsClient::begin(const char *host, const uint16_t *ports, size_t portCount, const char *password,
					  StatusCallback onStatus, LogCallback onLog)
{
	this->ports = ports;
	this->portCount = portCount;
	this->password = password;
	this->onStatus = onStatus;
	this->onLog = onLog;

	WebSocketsClient::begin(host, ports[0], "/");
	onEvent([this](WStype_t type, uint8_t *payload, size_t length)
			{ handleEvent(type, payload, length); });
	setReconnectInterval(RECONNECT_INTERVAL);
	// Detect a dead connection (e.g. PC crashed), otherwise the LEDs would stay on
	enableHeartbeat(15000, 3000, 2);
}

void ObsClient::loop()
{
	unsigned long previousFail = _lastConnectionFail;
	WebSocketsClient::loop();

	if (disconnectRequested)
	{
		disconnectRequested = false;
		disconnect();
	}

	if (!isConnected())
	{
		// Try the next port after a failed attempt, but first retry a port that has worked before
		if (_client.status == WSC_NOT_CONNECTED && _lastConnectionFail != previousFail)
		{
			if (!keepPort)
			{
				portIndex = (portIndex + 1) % portCount;
				_port = ports[portIndex];
			}
			keepPort = false;
		}
		return;
	}

	if (state == DETECTING && millis() - connectedAt >= HELLO_TIMEOUT)
	{
		onLog("[OBS] No Hello received, using protocol 4.x");
		state = AUTHENTICATING;
		send("{\"request-type\":\"GetAuthRequired\",\"message-id\":\"auth-info\"}");
	}
	else if ((state == READY_V4 || state == READY_V5) && millis() - lastPoll >= POLL_INTERVAL)
	{
		// Polling also covers events that were missed or requests OBS refused while starting
		requestStatus();
	}
}

void ObsClient::handleEvent(WStype_t type, uint8_t *payload, size_t length)
{
	switch (type)
	{
	case WStype_CONNECTED:
		onLog("[OBS] Connected to port " + String(_port));
		state = DETECTING;
		connectedAt = millis();
		break;

	case WStype_DISCONNECTED:
		if (state != DISCONNECTED)
		{
			onLog("[OBS] Disconnected");
		}
		state = DISCONNECTED;
		setStatus(false, false);
		break;

	case WStype_TEXT:
	{
		JSONVar json = JSON.parse((const char *)payload);
		if (json.hasOwnProperty("op"))
		{
			handleV5(json);
		}
		else if (json.hasOwnProperty("message-id") || json.hasOwnProperty("update-type"))
		{
			handleV4(json);
		}
		else
		{
			onLog("[OBS] Unknown message received");
		}
		break;
	}

	default:
		break;
	}
}

void ObsClient::handleV4(JSONVar &json)
{
	if (json.hasOwnProperty("update-type"))
	{
		if (state == READY_V4)
		{
			handleV4Event(toString(json["update-type"]));
		}
		return;
	}

	String id = toString(json["message-id"]);
	if (toString(json["status"]) != "ok")
	{
		onLog("[OBS] Request " + id + " failed: " + toString(json["error"]));
		return;
	}

	if (id == "auth-info")
	{
		if ((bool)json["authRequired"])
		{
			String auth = createAuthentication((const char *)json["salt"], (const char *)json["challenge"]);
			send("{\"request-type\":\"Authenticate\",\"message-id\":\"auth\",\"auth\":\"" + auth + "\"}");
		}
		else
		{
			setReady(READY_V4);
		}
	}
	else if (id == "auth")
	{
		setReady(READY_V4);
	}
	else if (id == "status" && state == READY_V4)
	{
		setStatus((bool)json["streaming"], (bool)json["recording"] && !(bool)json["recording-paused"]);
	}
}

// "Starting" and "Stopping" are ignored on purpose, OBS is live from "Started" to "Stopped"
void ObsClient::handleV4Event(const String &type)
{
	if (type == "StreamStarted")
	{
		setStatus(true, recording);
	}
	else if (type == "StreamStopped")
	{
		setStatus(false, recording);
	}
	else if (type == "RecordingStarted" || type == "RecordingResumed")
	{
		setStatus(streaming, true);
	}
	else if (type == "RecordingStopped" || type == "RecordingPaused")
	{
		setStatus(streaming, false);
	}
	else if (type == "Exiting")
	{
		onLog("[OBS] OBS is closing");
		disconnectRequested = true;
	}
}

void ObsClient::handleV5(JSONVar &json)
{
	JSONVar data = json["d"];
	switch ((int)json["op"])
	{
	case 0: // Hello
	{
		onLog("[OBS] Using protocol 5.x, obs-websocket " + toString(data["obsWebSocketVersion"]));
		state = AUTHENTICATING;
		String message = "{\"op\":1,\"d\":{\"rpcVersion\":1,\"eventSubscriptions\":" + String(SUBSCRIPTION_GENERAL | SUBSCRIPTION_OUTPUTS);
		if (data.hasOwnProperty("authentication"))
		{
			String auth = createAuthentication((const char *)data["authentication"]["salt"], (const char *)data["authentication"]["challenge"]);
			message += ",\"authentication\":\"" + auth + "\"";
		}
		send(message + "}}");
		break;
	}

	case 2: // Identified
		setReady(READY_V5);
		break;

	case 5: // Event
		if (state == READY_V5)
		{
			handleV5Event(data);
		}
		break;

	case 7: // RequestResponse
	{
		// OBS refuses requests while it is still starting, polling tries again
		if (state != READY_V5 || !(bool)data["requestStatus"]["result"])
		{
			break;
		}
		JSONVar response = data["responseData"];
		String request = toString(data["requestType"]);
		if (request == "GetStreamStatus")
		{
			setStatus((bool)response["outputActive"] || (bool)response["outputReconnecting"], recording);
		}
		else if (request == "GetRecordStatus")
		{
			setStatus(streaming, (bool)response["outputActive"] && !(bool)response["outputPaused"]);
		}
		break;
	}

	default:
		break;
	}
}

void ObsClient::handleV5Event(JSONVar &data)
{
	String type = toString(data["eventType"]);
	if (type == "ExitStarted")
	{
		onLog("[OBS] OBS is closing");
		disconnectRequested = true;
		return;
	}
	if (type != "StreamStateChanged" && type != "RecordStateChanged")
	{
		return;
	}

	// "Starting", "Stopping" and "Reconnecting" are ignored on purpose,
	// OBS is live from "Started" to "Stopped"
	String output = toString(data["eventData"]["outputState"]);
	bool active;
	if (output == "OBS_WEBSOCKET_OUTPUT_STARTED" || output == "OBS_WEBSOCKET_OUTPUT_RESUMED" || output == "OBS_WEBSOCKET_OUTPUT_RECONNECTED")
	{
		active = true;
	}
	else if (output == "OBS_WEBSOCKET_OUTPUT_STOPPED" || output == "OBS_WEBSOCKET_OUTPUT_PAUSED")
	{
		active = false;
	}
	else
	{
		return;
	}

	if (type == "StreamStateChanged")
	{
		setStatus(active, recording);
	}
	else
	{
		setStatus(streaming, active);
	}
}

void ObsClient::setReady(State readyState)
{
	onLog("[OBS] Ready");
	state = readyState;
	keepPort = true;
	// OBS may already be live, so do not wait for the first event
	requestStatus();
}

void ObsClient::requestStatus()
{
	lastPoll = millis();
	if (state == READY_V4)
	{
		send("{\"request-type\":\"GetStreamingStatus\",\"message-id\":\"status\"}");
	}
	else
	{
		send("{\"op\":6,\"d\":{\"requestType\":\"GetStreamStatus\",\"requestId\":\"stream\"}}");
		send("{\"op\":6,\"d\":{\"requestType\":\"GetRecordStatus\",\"requestId\":\"record\"}}");
	}
}

void ObsClient::setStatus(bool newStreaming, bool newRecording)
{
	if (newStreaming == streaming && newRecording == recording)
	{
		return;
	}
	streaming = newStreaming;
	recording = newRecording;
	onLog(String("[OBS] Streaming: ") + (streaming ? "yes" : "no") + ", recording: " + (recording ? "yes" : "no"));
	onStatus(streaming, recording);
}

void ObsClient::send(String message)
{
	sendTXT(message);
}

// Identical for 4.x and 5.x: base64(sha256(base64(sha256(password + salt)) + challenge))
String ObsClient::createAuthentication(const char *salt, const char *challenge)
{
	if (password.length() == 0)
	{
		onLog("[OBS] OBS requires a password, please set OBS_PASSWORD in secrets.h");
	}

	unsigned char hash[32];
	String secret = password + String(salt);
	mbedtls_sha256((const unsigned char *)secret.c_str(), secret.length(), hash, 0);
	String response = base64::encode(hash, sizeof(hash)) + String(challenge);
	mbedtls_sha256((const unsigned char *)response.c_str(), response.length(), hash, 0);
	return base64::encode(hash, sizeof(hash));
}
