#pragma once

#include <string>

/** TCP JSON-line forwarding of STT to a PC (namespace "dictation": pc_host, pc_port). */

void DictationForwardInit();
void DictationForwardSetEnabled(bool enabled);
bool DictationForwardIsEnabled();
/** True if NVS/menuconfig provides a non-empty pc_host (otherwise enqueue is a no-op). */
bool DictationForwardHasPcTarget();

/** True when CONFIG_DICTATION_RELAY_VIA_CLOUD: TCP forward disabled; server sends to Connector. */
bool DictationUsesCloudRelay();

/** Effective target (NVS dictation/pc_host + pc_port, with menuconfig fallback). */
std::string DictationForwardGetPcHost();
int DictationForwardGetPcPort();
/** Persist target into NVS (namespace dictation): pc_host/pc_port. */
void DictationForwardSetPcTarget(const std::string& host, int port);

/** Persisted in NVS dictation/pc_display_mode: "subtitle" | "inject" | "both". */
std::string DictationForwardGetPcDisplayMode();
void DictationForwardSetPcDisplayMode(const std::string& mode);

/** Thread-safe: enqueue one line {"v":1,"text","seq","final"} for the worker task to TCP-send. */
void DictationForwardEnqueueStt(const std::string& utf8_text, bool is_final);

/** Thread-safe: enqueue a control event line, e.g. {"v":1,"type":"control","event":"clear"} */
void DictationForwardEnqueueControl(const std::string& event);
