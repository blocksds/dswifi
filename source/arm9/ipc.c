// SPDX-License-Identifier: MIT
//
// Copyright (C) 2005-2006 Stephen Stair - sgstair@akkit.org - http://www.akkit.org
// Copyright (C) 2025-2026 Antonio Niño Díaz

#include <netinet/in.h>
#include <stdlib.h>
#include <errno.h>

#include <nds.h>
#include <nds/arm9/cp15_asm.h>
#include <dswifi9.h>

#include "arm9/ipc.h"
#include "arm9/lwip/lwip_nds.h"
#include "arm9/wifi_arm9.h"
#include "common/common_ntr_defs.h"
#include "common/ieee_defs.h"
#include "common/spinlock.h"

// Cached mirror. This should only be used when initializing the struct
static Wifi_MainStruct *WifiDataCached = NULL;

// Uncached mirror. This must be used by ARM9 code communicating with the ARM7.
volatile Wifi_MainStruct *WifiData = NULL;

static volatile bool dswifi_running;

void Wifi_CallSyncHandler(void)
{
    fifoSendValue32(FIFO_DSWIFI, WIFI_SYNC);
}

static void wifiValue32Handler(u32 value, void *data)
{
    (void)data;

    switch (value)
    {
        case WIFI_SYNC:
            cothread_send_signal(DSWIFI_ARM9_SIGNAL);
            break;
        default:
            break;
    }
}

static int Wifi_Update_Thread(void *arg)
{
    (void)arg;

#ifdef DSWIFI_ENABLE_LWIP
    uint32_t initialize_lwip = (uint32_t)arg;

    if (initialize_lwip)
    {
        int ret = wifi_lwip_init();
        if (ret < 0)
            libndsCrash(__func__);
    }
#endif // DSWIFI_ENABLE_LWIP

    while (1)
    {
        if (!dswifi_running)
            break;

        Wifi_Update();

#ifdef DSWIFI_ENABLE_LWIP
        if (WifiData->curLibraryMode == DSWIFI_INTERNET)
            wifi_lwip_update();
#endif

        // Wait until we receive any FIFO message from the ARM7. The ARM7 sends
        // sync messages when there are new messages for the ARM9 to handle.
        //
        // This works even if there is some issue with the FIFO library (like a
        // missed sync event) because the thread will wake up at least once per
        // frame after the VBL.
        cothread_yield_irq_or_signal(IRQ_VBLANK, DSWIFI_ARM9_SIGNAL);
    }

#ifdef DSWIFI_ENABLE_LWIP
    wifi_lwip_deinit();
#endif

    return 0;
}

static bool Wifi_InitIPC(unsigned int flags)
{
    assert(WifiDataCached == NULL);

    // See comment at the top of Wifi_MainStruct
    WifiDataCached = aligned_alloc(CACHE_LINE_SIZE, sizeof(Wifi_MainStruct));
    if (WifiDataCached == NULL)
        return false;

    // Clear the struct
    memset(WifiDataCached, 0, sizeof(Wifi_MainStruct));
    DC_FlushRange(WifiDataCached, sizeof(Wifi_MainStruct));

    // Normally we will access the struct through an uncached mirror so that the
    // ARM7 and ARM9 always see the same values without any need for cache
    // management.
    WifiData = (Wifi_MainStruct *)memUncached(WifiDataCached);

    // Start in Internet mode by default for compatibility with old code.
    if (flags & WIFI_LOCAL_ONLY)
        WifiData->reqLibraryMode = DSWIFI_MULTIPLAYER_CLIENT;
    else
        WifiData->reqLibraryMode = DSWIFI_INTERNET;

    WifiData->reqMode = WIFIMODE_DISABLED;

    // Use the LED by default
    if ((flags & WIFI_DISABLE_LED) == 0)
        WifiData->reqFlags |= WFLAG_REQ_USELED;

    // Use DSi mode only if has been requested and we're running on a DSi
    if ((flags & WIFI_ATTEMPT_DSI_MODE) && isDSiMode())
        WifiData->reqFlags |= WFLAG_REQ_DSI_MODE;

    // Set the default host name from the firmware settings
    WifiData->hostPlayerNameLen = PersonalData->nameLen;
    for (u8 i = 0; i < PersonalData->nameLen; i++)
        WifiData->hostPlayerName[i] = PersonalData->name[i];

    // Send the cached mirror to the ARM7 (the ARM7 doesn't have cache, so the
    // cached address in main RAM is enough).
    fifoSendAddress(FIFO_DSWIFI, WifiDataCached);

    // Wait for the ARM7 to be ready
    // TODO: Add timeout?
    while ((WifiData->flags7 & WFLAG_ARM7_ACTIVE) == 0)
        cothread_yield_irq(IRQ_VBLANK);

    return true;
}

int Wifi_CheckInit(void)
{
    if (!WifiData)
        return 0;

    return 1;
}

bool Wifi_InitDefault(unsigned int flags)
{
    // You can't connect to WFC APs if the IP stack isn't initialized
    if ((flags & WIFI_LOCAL_ONLY) && (flags & WFC_CONNECT))
        return false;

    // DSi mode works only in Internet mode.
    if ((flags & WIFI_ATTEMPT_DSI_MODE) && (flags & WIFI_LOCAL_ONLY))
        return false;

    // Initialize the ARM7 side of the library and wait until it's ready
    if (!Wifi_InitIPC(flags))
        return false;

    // Clear FIFO queue
    while (fifoCheckValue32(FIFO_DSWIFI))
        fifoGetValue32(FIFO_DSWIFI);

    // Only start handling update events when everything else is ready
    fifoSetValue32Handler(FIFO_DSWIFI, wifiValue32Handler, 0);

    dswifi_running = true;

#ifdef DSWIFI_ENABLE_LWIP
    uint32_t initialize_lwip = (flags & WIFI_LOCAL_ONLY) ? false : true;
#else
    uint32_t initialize_lwip = false;
#endif

    // Increase the priority of this thread so that it always runs before
    // main(), which has priority 0
    // TODO: Do we really need 8 KB for this stack?
    cothread_t thread_id = cothread_create_priority(Wifi_Update_Thread, (void*)initialize_lwip,
                                                    8 * 1024, 32, COTHREAD_DETACHED);
    if (thread_id == -1)
        libndsCrash("DSWiFi thread creation failed");


    if (flags & WFC_CONNECT)
    {
#ifdef DSWIFI_ENABLE_LWIP
        int wifiStatus = ASSOCSTATUS_DISCONNECTED;

        Wifi_AutoConnect(); // request connect

        while (true)
        {
            // TODO: Stop using association status, use wifi mode
            wifiStatus = Wifi_AssocStatus(); // check status
            if (wifiStatus == ASSOCSTATUS_ASSOCIATED)
                break;
            if (wifiStatus == ASSOCSTATUS_CANNOTCONNECT)
                return false;
            cothread_yield_irq(IRQ_VBLANK);
        }
#else
        libndsCrash("DSWiFi built without lwIP");
#endif // DSWIFI_ENABLE_LWIP
    }

    return true;
}

bool Wifi_Deinit(void)
{
    // Only allow deinitializing DSWifi if the current mode is "disabled" and a
    // different mode hasn't been requested.
    if ((WifiData->reqMode != WIFIMODE_DISABLED) ||
        (WifiData->curMode != WIFIMODE_DISABLED))
        return false;

    dswifi_running = false;

    fifoSetValue32Handler(FIFO_DSWIFI, NULL, 0);

    fifoSendValue32(FIFO_DSWIFI, WIFI_DEINIT);

    while (WifiData->flags7 & WFLAG_ARM7_ACTIVE)
        cothread_yield_irq(IRQ_VBLANK);

    // Free the pointer in main RAM, not the one in the uncached mirror
    free(WifiDataCached);
    WifiDataCached = NULL;

    return true;
}

int Wifi_GetData(int datatype, int bufferlen, unsigned char *buffer)
{
    if (datatype < 0 || datatype >= MAX_WIFIGETDATA)
        return -1;

    switch (datatype)
    {
        case WIFIGETDATA_MACADDRESS:
            if (bufferlen < 6 || !buffer)
                return -1;
            memcpy(buffer, (void *)WifiData->MacAddr, 6);
            return 6;
        case WIFIGETDATA_NUMWFCAPS:
            return WifiData->wfc_number_of_configs;
        case WIFIGETDATA_RSSI:
            return WifiData->rssi;
    }

    return -1;
}

u32 Wifi_GetStats(int statnum)
{
    if (statnum < 0 || statnum >= NUM_WIFI_STATS)
        return 0;
    return WifiData->stats[statnum];
}

void Wifi_DisableWifi(void)
{
    WifiData->reqMode = WIFIMODE_DISABLED;
}

void Wifi_EnableWifi(void)
{
    WifiData->reqMode = WIFIMODE_NORMAL;
}

void Wifi_SetPromiscuousMode(int enable)
{
    if (enable)
        WifiData->reqFlags |= WFLAG_REQ_PROMISC;
    else
        WifiData->reqFlags &= ~WFLAG_REQ_PROMISC;
}

void Wifi_ScanModeFilter(Wifi_APScanFlags flags)
{
    WifiData->reqApScanFlags = flags;
    WifiData->reqMode = WIFIMODE_SCAN;
}

void Wifi_ScanMode(void)
{
    if (WifiData->curLibraryMode == DSWIFI_MULTIPLAYER_CLIENT)
        Wifi_ScanModeFilter(WSCAN_LIST_NDS_HOSTS);
    else if (WifiData->curLibraryMode == DSWIFI_INTERNET)
        Wifi_ScanModeFilter(WSCAN_LIST_AP_ALL);
    // Don't switch to scan mode when acting as a multiplayer host
}

void Wifi_IdleMode(void)
{
    WifiData->reqMode = WIFIMODE_NORMAL;
}

bool Wifi_LibraryModeReady(void)
{
    return WifiData->curLibraryMode == WifiData->reqLibraryMode;
}

void Wifi_InternetMode(void)
{
#ifdef DSWIFI_ENABLE_LWIP
    if (!wifi_lwip_enabled)
        return;

    WifiData->reqLibraryMode = DSWIFI_INTERNET;
    WifiData->reqMode = WIFIMODE_NORMAL;
#else
    libndsCrash("Internet mode not available without lwIP");
#endif
}

int Wifi_MultiplayerClientMode(size_t client_packet_size)
{
    // IEEE header, client AID, user data, FCS
    size_t client_size = HDR_DATA_MAC_SIZE + 1 + client_packet_size + 4;

    // Make sure client frames would fit in the space reserved for them
    if (client_size > MAC_CLIENT_RX_SIZE)
        return -1;

    WifiData->reqLibraryMode = DSWIFI_MULTIPLAYER_CLIENT;
    WifiData->reqMode = WIFIMODE_NORMAL;
    WifiData->reqReplyDataSize = client_size;

    return 0;
}

int Wifi_MultiplayerHostMode(int max_clients, size_t host_packet_size,
                             size_t client_packet_size)
{
    if (max_clients > WIFI_MAX_MULTIPLAYER_CLIENTS)
        max_clients = WIFI_MAX_MULTIPLAYER_CLIENTS;
    if (max_clients < 1)
        max_clients = 1;

    // IEEE header, client time, client bits, user data, FCS
    size_t host_size = HDR_DATA_MAC_SIZE + 2 + 2 + host_packet_size + 4;
    // IEEE header, client AID, user data, FCS
    size_t client_size = HDR_DATA_MAC_SIZE + 1 + client_packet_size + 4;

    // Make sure client frames would fit in the space reserved for them
    if (client_size > MAC_CLIENT_RX_SIZE)
        return -1;

    // Make sure CMD frames would fit in the buffer reserved for them
    if (HDR_TX_SIZE + host_size > MAC_CMDBUF_SIZE)
        return -1;

    WifiData->reqLibraryMode = DSWIFI_MULTIPLAYER_HOST;
    WifiData->reqMaxClients = max_clients;
    WifiData->reqCmdDataSize = host_size;
    WifiData->reqReplyDataSize = client_size;

    WifiData->reqMode = WIFIMODE_ACCESSPOINT;
    WifiData->reqFlags |= WFLAG_REQ_ALLOWCLIENTS;

    return 0;
}

void Wifi_MultiplayerAllowNewClients(bool allow)
{
    if (allow)
        WifiData->reqFlags |= WFLAG_REQ_ALLOWCLIENTS;
    else
        WifiData->reqFlags &= ~WFLAG_REQ_ALLOWCLIENTS;
}

void Wifi_MultiplayerHostName(const void *buffer, u8 len)
{
    // Copy data blindly: DSWifi doesn't use it for anything, it just sends it
    // as it is to the clients.
    WifiData->hostPlayerNameLen = len;
    memcpy((void *)WifiData->hostPlayerName, buffer, DSWIFI_BEACON_NAME_SIZE);
}

void Wifi_MultiplayerKickClientByAID(int association_id)
{
    if ((association_id < 1) || (association_id > WIFI_MAX_MULTIPLAYER_CLIENTS))
        return;

    WifiData->clients.reqKickClientAIDMask |= BIT(association_id);
}

void Wifi_SetChannel(int channel)
{
    if (channel < 1 || channel > 13)
        return;

    WifiData->reqChannel = channel;
}

int Wifi_TxBufferAllocBuffer(size_t total_size)
{
    u8 *txbufData = (u8 *)WifiData->txbufData;

    u32 write_idx = WifiData->txbufWrite;
    u32 read_idx = WifiData->txbufRead;

    assert((read_idx & 3) == 0); // Packets must be aligned to 32 bit
    assert((write_idx & 3) == 0);

    if (read_idx <= write_idx)
    {
        if ((write_idx + total_size) >= WIFI_TXBUFFER_SIZE)
        {
            // The packet doesn't fit at the end of the buffer:
            //
            //                    | NEW |
            //
            // | ......... | XXXX | . |           ("X" = Used, "." = Empty)
            //            RD      WR

            // Try to fit it at the beginning. Don't wrap it.
            if (total_size >= read_idx)
            {
                // The packet doesn't fit anywhere:

                // | NEW |            | NEW |
                //
                // | . | XXXXXXXXXXXX | . |
                //     RD             WR
                return -1;
            }

            // Write the stop marker before we write the wrap marker
            write_u32(txbufData + 0, 0);

            COMPILER_MEMORY_BARRIER();

            write_u32(txbufData + write_idx, WIFI_SIZE_WRAP);
            write_idx = 0;
        }
        else
        {
            // The packet fits at the end:
            //
            //               | NEW |
            //
            // | .... | XXXX | ...... |
            //       RD      WR
        }
    }
    else
    {
        if ((write_idx + total_size) >= read_idx)
        {
            //      | NEW |
            //
            // | XX | . | XXXXXXXXXXX |
            //     WR   RD

            return -1;
        }

        //      | NEW |
        //
        // | XX | ........ | XXXX |
        //     WR          RD
    }

    return write_idx;
}
