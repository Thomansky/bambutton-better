#pragma once
#include <Arduino.h>
struct MDNSResponder { IPAddress queryHost(const String &, uint32_t) { return IPAddress(0); } };
static MDNSResponder MDNS;
