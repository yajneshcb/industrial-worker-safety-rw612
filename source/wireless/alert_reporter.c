/*
 * Copyright 2026
 * Module: Alert Reporter & Telemetry Dispatcher
 * Platform: NXP FRDM-RW612
 */

#include "alert_reporter.h"
#include "wifi_manager.h"
#include "app_config.h"
#include "fsl_debug_console.h"
#include <stdio.h>

/*******************************************************************************
 * Global Metrics Live State
 ******************************************************************************/
volatile uint32_t g_telemetryPacketsSent = 0U;
volatile uint32_t g_emergencyAlertsSent  = 0U;
volatile uint32_t g_offlineQueueCount    = 0U;
volatile uint32_t g_lastPacketId         = 0U;

static const char *GetStateString(SafetyState_t state)
{
    switch (state)
    {
        case SAFETY_STATE_WARNING:   return "WARNING";
        case SAFETY_STATE_EMERGENCY: return "EMERGENCY";
        case SAFETY_STATE_NORMAL:
        default:                     return "NORMAL";
    }
}

static const char *GetHazardString(HazardType_t hazard)
{
    switch (hazard)
    {
        case HAZARD_HIGH_TEMPERATURE: return "HIGH_TEMP";
        case HAZARD_GAS_LEAK:         return "GAS_LEAK";
        case HAZARD_FALL_DETECTED:    return "FALL_DETECTED";
        case HAZARD_MANUAL_SOS:       return "MANUAL_SOS";
        case HAZARD_SENSOR_FAULT:     return "SENSOR_FAULT";
        case HAZARD_NONE:
        default:                      return "NONE";
    }
}

/* Split a float into sign / integer / 2-decimal fraction so negatives print as valid JSON
 * (the old (x100 / 100, x100 % 100) form produced e.g. "-5.-25" for negative values). */
typedef struct { const char *sign; int whole; int frac; } Fixed2_t;

static Fixed2_t ToFixed2(float val)
{
    Fixed2_t out;
    int32_t centi = (int32_t)(val * 100.0f);
    out.sign = "";
    if (centi < 0)
    {
        out.sign = "-";
        centi    = -centi;
    }
    out.whole = (int)(centi / 100);
    out.frac  = (int)(centi % 100);
    return out;
}

#define OFFLINE_QUEUE_CAPACITY 16U

static TelemetryPacket_t s_offlineRing[OFFLINE_QUEUE_CAPACITY];
static uint32_t          s_ringHead  = 0U;
static uint32_t          s_ringTail  = 0U;
static uint32_t          s_ringCount = 0U;

static int FormatTelemetryJson(const TelemetryPacket_t *pkt, char *out, size_t outSize)
{
    Fixed2_t t  = ToFixed2(pkt->temperature_c);
    Fixed2_t a  = ToFixed2(pkt->accel_magnitude_g);
    Fixed2_t ax = ToFixed2(pkt->accel_x_g);
    Fixed2_t ay = ToFixed2(pkt->accel_y_g);
    Fixed2_t az = ToFixed2(pkt->accel_z_g);
    Fixed2_t g  = ToFixed2(pkt->gas_ppm);
    Fixed2_t gv = ToFixed2(pkt->gas_adc_pin_voltage_v);

    return snprintf(out, outSize,
           "{\"id\":%u,\"uptime_ms\":%u,"
           "\"temp\":%s%d.%02d,\"accel\":%s%d.%02d,"
           "\"accel_x\":%s%d.%02d,\"accel_y\":%s%d.%02d,\"accel_z\":%s%d.%02d,"
           "\"gas\":%s%d.%02d,\"gas_raw\":%u,\"gas_adc_v\":%s%d.%02d,"
           "\"state\":\"%s\",\"hazard\":\"%s\","
           "\"sos\":%s,\"sensors_ok\":%s,"
           "\"temp_ok\":%s,\"mpu_ok\":%s,\"gas_ok\":%s,"
           "\"offline_queue_count\":%u}",
           (unsigned int)pkt->message_id,
           (unsigned int)pkt->timestamp_ms,
           t.sign,  t.whole,  t.frac,
           a.sign,  a.whole,  a.frac,
           ax.sign, ax.whole, ax.frac,
           ay.sign, ay.whole, ay.frac,
           az.sign, az.whole, az.frac,
           g.sign,  g.whole,  g.frac,
           (unsigned int)pkt->gas_raw_adc,
           gv.sign, gv.whole, gv.frac,
           GetStateString(pkt->state),
           GetHazardString(pkt->hazard),
           pkt->sos_active ? "true" : "false",
           pkt->sensors_ok ? "true" : "false",
           pkt->temp_ok ? "true" : "false",
           pkt->mpu_ok ? "true" : "false",
           pkt->gas_ok ? "true" : "false",
           (unsigned int)g_offlineQueueCount);
}

static void OfflineRing_Push(const TelemetryPacket_t *pkt)
{
    if (s_ringCount >= OFFLINE_QUEUE_CAPACITY)
    {
        /* Overwrite oldest entry when ring is full */
        s_ringHead = (s_ringHead + 1U) % OFFLINE_QUEUE_CAPACITY;
        s_ringCount--;
    }
    s_offlineRing[s_ringTail] = *pkt;
    s_ringTail = (s_ringTail + 1U) % OFFLINE_QUEUE_CAPACITY;
    s_ringCount++;
    g_offlineQueueCount = s_ringCount;
}

static bool DispatchPacketToTransport(const TelemetryPacket_t *pkt, bool printSerial)
{
    /*
     * Single-line JSON, prefixed with [TELEMETRY] so serial_bridge.py can find it among other logs.
     * 'uptime_ms' is deliberately NOT called 'timestamp_ms': the dashboard treats timestamp_ms as
     * epoch time and would show 1970 dates for a device uptime counter.
     */
    char payload[560];
    int payloadLength = FormatTelemetryJson(pkt, payload, sizeof(payload));

    if ((payloadLength > 0) && ((size_t)payloadLength < sizeof(payload)))
    {
        if (printSerial)
        {
            PRINTF("[TELEMETRY] %s\r\n", payload);
        }
        return WIFI_Manager_QueuePayload(payload);
    }
    return false;
}

/*******************************************************************************
 * Alert Reporter Implementations
 ******************************************************************************/

void ALERT_Reporter_Init(void)
{
    g_telemetryPacketsSent = 0U;
    g_emergencyAlertsSent  = 0U;
    g_offlineQueueCount    = 0U;
    g_lastPacketId         = 0U;
    s_ringHead             = 0U;
    s_ringTail             = 0U;
    s_ringCount            = 0U;
}

bool ALERT_Reporter_SendTelemetry(const TelemetryPacket_t *packet)
{
    if (packet == NULL)
    {
        return false;
    }

    g_lastPacketId = packet->message_id;

    /* Always dispatch structured JSON to USB debug console (MCU-Link VCOM) */
    if (DispatchPacketToTransport(packet, true))
    {
        g_telemetryPacketsSent++;
        return true;
    }

    /* Buffer up to 16 packets in the offline ring buffer when Wi-Fi is unavailable */
    OfflineRing_Push(packet);
    return false;
}

bool ALERT_Reporter_SendEmergencyAlert(const TelemetryPacket_t *packet)
{
    if (packet == NULL)
    {
        return false;
    }

    g_lastPacketId = packet->message_id;
    g_emergencyAlertsSent++;

    /* Always dispatch immediate emergency JSON to USB debug console (MCU-Link VCOM) */
    if (DispatchPacketToTransport(packet, true))
    {
        g_telemetryPacketsSent++;
        return true;
    }

    OfflineRing_Push(packet);
    return false;
}

void ALERT_Reporter_ProcessQueue(void)
{
    if ((s_ringCount == 0U) || !WIFI_Manager_CanQueue())
    {
        return;
    }

    TelemetryPacket_t buffered = s_offlineRing[s_ringHead];
    if (DispatchPacketToTransport(&buffered, false))
    {
        s_ringHead = (s_ringHead + 1U) % OFFLINE_QUEUE_CAPACITY;
        s_ringCount--;
        g_offlineQueueCount = s_ringCount;
        g_telemetryPacketsSent++;
    }
}


