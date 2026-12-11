#pragma once

// The gateway's standard Resources: every gateway exposes the same quick
// status and the same controls, on the normal Resource topics, so a dashboard
// or the backend reads and drives any gateway the way it does any device.
//
// Read only:
//   gateway:clients           ManagedSensor<int>   sessions, all downlinks
//   gateway:uplink            ManagedSensor<bool>  MQTT uplink connected
//   gateway:rx_dropped        ManagedSensor<int>   ESP-NOW frames dropped (cumulative)
//   gateway:msgs_from_local   ManagedSensor<int>   messages from children (cumulative)
//   gateway:msgs_from_remote  ManagedSensor<int>   messages from the broker (cumulative)
//   gateway:web_dashboard:url ManagedSensor<string> where the dashboard is;
//                                                   unavailable while it is not up
//
// The controls, all remembered across reboots:
//   gateway:downlink:espnow   ManagedState<bool>   serve children over ESP-NOW
//   gateway:downlink:tcp      ManagedState<bool>   serve children over TCP
//   gateway:web_dashboard     ManagedState<bool>   the application's local web page
//   gateway:hardware_trace    ManagedState<bool>   per-hop trace of <device>/hardware
//
// A downlink the gateway does not have, and the web dashboard of an application
// that gives no hooks, are not declared. There is deliberately no control for
// the uplink: switched off remotely, nothing could switch it back on.
//
// The counters wrap at 2^31; a consumer derives rates from two samples.
namespace GatewayResources
{
// Declares the controls this gateway has. Once, before NightMare starts.
void declare(bool espnow, bool tcp, bool webDashboard);
// Refreshes the sensors at most every NM_GATEWAY_STATUS_INTERVAL_MS and
// mirrors state changes made by commands. Runs in the gateway tick.
void tick();
}
