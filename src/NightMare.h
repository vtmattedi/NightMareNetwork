#pragma once

#include <NightMare/Features.h>
#include <NightMare/HardwareProfile.h>
#include <NightMare/HardwareDefinitions.h>
#include <Core/NightMareTypes.h>
#include <Core/DeviceIdentity.h>
#include <Core/RuntimeState.h>
#include <Core/SystemState.h>
#include <Core/Time.h>
#include <Core/Config.h>
#include <Core/NetResources.h>
#include <Core/Logs.h>
#include <Network/Connectivity.h>
#include <Network/GatewayCandidate.h>
#include <Plataform/ESP32/NightMareESP.h>

#if NM_ENABLE_SETTINGS
#include <Core/StateStore.h>
#endif
#if NM_ENABLE_RESOURCES
#include <Core/ResourcesManager.h>
#endif
#if NM_ENABLE_NETWORK
#include <Network/NmConnection.h>
#endif
#if NM_ENABLE_MQTT
#include <Network/MQTT/NmMqttConnection.h>
#endif
#if NM_NETWORK_ESPNOW
#include <Network/EspNow/NmEspNowConnection.h>
#endif
#if NM_ENABLE_CONSOLE
#include <Core/NightMareCommand.h>
#endif
#if NM_ENABLE_SCHEDULER
#include <Core/Scheduler.h>
#endif
#if NM_ENABLE_TELEMETRY
#include <Core/Telemetry.h>
#endif
#if NM_ENABLE_WIFI_RADIO
#include <Network/WiFiRadio/NmWifiRadioService.h>
#endif
#if NM_ENABLE_WIFI
#include <Network/WiFiIP/NmWifiService.h>
#endif
#if NM_ENABLE_TIME_SYNC
#include <Util/TimeSyncronization.h>
#endif
#if NM_ENABLE_OTA_ARDUINO
#include <Util/OTA.h>
#endif
#if NM_ENABLE_OTA_STREAM
#include <Ota/OtaService.h>
#endif
#if NM_ENABLE_HTTP
#include <HTTP/http.h>
#endif
#if NM_ENABLE_WEBSOCKET
#include <HTTP/websockets.h>
#endif
#if NM_ENABLE_LVGL
#include <Util/LVGL_Util.h>
#endif
#if NM_ENABLE_GATEWAY
#include <Gateway/NightMareGateway.h>
#endif

static const char MattediWorksPresents[] = "\r\n\r\n\033[1;97mMattedi\033[0m\033[38;5;208mWorks\033[0m \033[3mpresents:\033[0m";

static const char NightMareNetworkFiglet[] = R"FIG(

 _   _ _       _     _   __  __                _   _      _                      _    
| \ | (_) __ _| |__ | |_|  \/  | __ _ _ __ ___| \ | | ___| |___      _____  _ __| | __
|  \| | |/ _` | '_ \| __| |\/| |/ _` | '__/ _ \  \| |/ _ \ __\ \ /\ / / _ \| '__| |/ /
| |\  | | (_| | | | | |_| |  | | (_| | | |  __/ |\  |  __/ |_ \ V  V / (_) | |  |   < 
|_| \_|_|\__, |_| |_|\__|_|  |_|\__,_|_|  \___|_| \_|\___|\__| \_/\_/ \___/|_|  |_|\_\
         |___/                                                                            

)FIG";
