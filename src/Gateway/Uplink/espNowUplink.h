#pragma once
// A gateway whose uplink is another gateway: it joins the parent over ESP-NOW,
// like any device, and carries the traffic of everything behind it.
#include <NightMare/Features.h>
#if NM_GATEWAY_ESPNOW_UPLINK
#include <Gateway/Uplink/GatewayUplink.h>

const GatewayUplink &espNow_uplink();

// One pass of the uplink's own task: opens a new session, then sends what is
// queued. Public for the host test, which has no tasks.
void espNowUplink_process();

#endif // NM_GATEWAY_ESPNOW_UPLINK
