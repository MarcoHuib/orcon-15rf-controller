#pragma once
class WebServer;

namespace integration_probe {
void earlyBegin();
void afterEarlyBegin();
void begin(WebServer& server);
void loop();
bool matterEnabled();
bool integrationsConfigured();
bool otaConfirmReady();
bool otaConfirmWebFresh();
bool confirmHapPairing();   // the Heltec's local PRG press, after an owner request
}
