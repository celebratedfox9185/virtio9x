/*
 * ndis4x.h - the slice of the NDIS 4.0 miniport interface this pack needs.
 *
 * Why this file exists instead of `#include <ndis.h>`:
 *
 *  * the 9x DDK's ndis.h is the *Windows for Workgroups* MAC/protocol header
 *    (`NdisRegisterMac`, `NdisOpenAdapter`, `NDIS_MAC_CHARACTERISTICS`), not
 *    the miniport header the shipping Windows 9x NIC drivers are built
 *    against, so it does not declare a single NdisM... function;
 *  * Microsoft's NT-style ndis.h (the one those drivers were built with) is
 *    not in the 98 DDK at all, and it is not redistributable anyway.
 *
 * The interface is a fixed ABI, and it is documented by the drivers that are
 * on the Windows 98 SE CD: they are PE32 images whose import table names the
 * services below, resolved by NDIS.VXD at load time (see docs/net-9x.md and
 * tools/peimport.py, which reads those tables).  What is written here is the
 * subset this driver uses, with the two 9x-specific facts it depends on:
 *
 *  1. the wrapper is initialised with `NdisInitializeWrapper` (the 9x DDK's
 *     own declaration - NT calls the same thing NdisMInitializeWrapper), and
 *     the miniport is then registered with `NdisMRegisterMiniport` and an
 *     `NDIS_MINIPORT_CHARACTERISTICS` whose version bytes say 4.0;
 *  2. a 9x miniport *indicates receive* through the EthFilter helpers
 *     (`EthFilterDprIndicateReceive`), not through the NT-style
 *     `NdisMIndicateReceivePacket` - the latter is a macro on NT and is not
 *     one of the names 9x's NDIS.VXD resolves.  The first argument is the
 *     Ethernet filter NDIS keeps for the adapter, which is the EthDB field of
 *     the wrapper's miniport block at offset 0xD8 (measured: every 9x
 *     miniport on the 98 SE CD pushes `[handle+0xD8]` at its indication call
 *     sites - see docs/net-9x.md).
 */
#ifndef NDIS4X_H
#define NDIS4X_H

#include "v9x32.h"

typedef unsigned char       UCHAR, *PUCHAR;
typedef unsigned short      USHORT, *PUSHORT;
typedef unsigned long       ULONG, *PULONG;
typedef unsigned int        UINT, *PUINT;
typedef long                INT, *PINT;
typedef long                NTSTATUS;
typedef unsigned char       BOOLEAN, *PBOOLEAN;
typedef void                *PVOID;
typedef char                *PCHAR;
typedef void                VOID;
typedef short               CSHORT;
typedef long                LONG, *PLONG;

typedef void                *NDIS_HANDLE, *PNDIS_HANDLE;

/* a physical address, as the NDIS memory services take it */
typedef struct {
    unsigned long LowPart;
    long          HighPart;
} NDIS_PHYSICAL_ADDRESS, *PNDIS_PHYSICAL_ADDRESS;
typedef unsigned long long  LONGLONG_ALIGN;

typedef struct {
    USHORT Length;
    USHORT MaximumLength;
    USHORT *Buffer;
} NDIS_STRING, *PNDIS_STRING;

typedef int NDIS_STATUS, *PNDIS_STATUS;

#define NDIS_STATUS_SUCCESS             ((NDIS_STATUS)0x00000000L)
#define NDIS_STATUS_PENDING             ((NDIS_STATUS)0x00000103L)
#define NDIS_STATUS_NOT_SUPPORTED       ((NDIS_STATUS)0xC00000BBL)
#define NDIS_STATUS_FAILURE             ((NDIS_STATUS)0xC0000001L)
#define NDIS_STATUS_RESOURCES           ((NDIS_STATUS)0xC000009AL)
#define NDIS_STATUS_INVALID_LENGTH      ((NDIS_STATUS)0xC0010014L)
#define NDIS_STATUS_INVALID_DATA        ((NDIS_STATUS)0xC0010015L)
#define NDIS_STATUS_BUFFER_TOO_SHORT    ((NDIS_STATUS)0xC0010016L)
#define NDIS_STATUS_INVALID_OID         ((NDIS_STATUS)0xC0010017L)
#define NDIS_STATUS_MEDIA_CONNECT       ((NDIS_STATUS)0x4001000BL)
#define NDIS_STATUS_MEDIA_DISCONNECT    ((NDIS_STATUS)0x4001000CL)

#define NDIS_MEMORY_CONTIGUOUS          0x00000001
#define NDIS_MEMORY_NONCACHED           0x00000002

/* ------------------------------------------------------------------ *
 * mediums
 * ------------------------------------------------------------------ */
typedef enum _NDIS_MEDIUM {
    NdisMedium802_3 = 0,
    NdisMedium802_5,
    NdisMediumFddi,
    NdisMediumWan,
    NdisMediumLocalTalk,
    NdisMediumDix,
    NdisMediumArcnetRaw,
    NdisMediumArcnet878_2,
    NdisMediumAtm,
    NdisMediumWirelessWan,
    NdisMediumIrda,
    NdisMediumBpc,
    NdisMediumCoWan,
    NdisMedium1394,
    NdisMaximumMedium
} NDIS_MEDIUM, *PNDIS_MEDIUM;

#define NDIS_INTERFACE_TYPE ULONG
#define NdisInterfacePci    5           /* PCIBus, in the NT bus numbering */

/* ------------------------------------------------------------------ *
 * the packet and buffer structures
 *
 * NDIS_BUFFER is an MDL: the packet walk in the send path reads the chain's
 * Next pointer and asks NdisQueryBuffer for the rest, which is what the
 * shipping 9x drivers do as well (they import NdisQueryBuffer,
 * NdisQueryBufferOffset and NDIS_BUFFER_TO_SPAN_PAGES).
 * ------------------------------------------------------------------ */
typedef struct _NDIS_BUFFER {
    struct _NDIS_BUFFER *Next;          /*  0 */
    USHORT Size;                        /*  4 */
    USHORT MdlFlags;                    /*  6 */
    void   *Process;                    /*  8 */
    void   *MappedSystemVa;             /* 12 */
    void   *StartVa;                    /* 16 */
    ULONG   ByteCount;                  /* 20 */
    ULONG   ByteOffset;                 /* 24 */
} NDIS_BUFFER, *PNDIS_BUFFER;

typedef struct _NDIS_PACKET_PRIVATE {
    UINT    PhysicalCount;              /*  0 */
    UINT    TotalLength;                /*  4 */
    PNDIS_BUFFER Head;                  /*  8 */
    PNDIS_BUFFER Tail;                  /* 12 */
    void   *Pool;                       /* 16 */
    UINT    Count;                      /* 20 */
    ULONG   Flags;                      /* 24 */
    BOOLEAN ValidCounts;                /* 28 */
    UCHAR   NdisPacketFlags;            /* 29 */
    USHORT  NdisPacketOobOffset;        /* 30 */
} NDIS_PACKET_PRIVATE;                  /* 32 bytes */

typedef struct _NDIS_PACKET {
    NDIS_PACKET_PRIVATE Private;
    union {
        struct {
            UCHAR MiniportReserved[2 * sizeof(PVOID)];
            UCHAR WrapperReserved[2 * sizeof(PVOID)];
        };
        struct {
            UCHAR MiniportReservedEx[3 * sizeof(PVOID)];
            UCHAR WrapperReservedEx[sizeof(PVOID)];
        };
        UCHAR MacReserved[4 * sizeof(PVOID)];
    };
    ULONG Reserved[2];
    UCHAR ProtocolReserved[1];
} NDIS_PACKET, *PNDIS_PACKET, **PPNDIS_PACKET;

/* NdisQueryPacket is inline code on this side of the interface (as it is in
 * Microsoft's header): the counts live in the packet's private part. */
static void NdisQueryPacket(PNDIS_PACKET Packet, PUINT PhysicalBufferCount,
                            PUINT BufferCount, PNDIS_BUFFER *FirstBuffer,
                            PUINT TotalPacketLength)
{
    if (FirstBuffer)
        *FirstBuffer = Packet->Private.Head;
    if (TotalPacketLength)
        *TotalPacketLength = Packet->Private.TotalLength;
    if (BufferCount)
        *BufferCount = Packet->Private.Count;
    if (PhysicalBufferCount)
        *PhysicalBufferCount = Packet->Private.PhysicalCount;
}

/* ------------------------------------------------------------------ *
 * configuration space
 * ------------------------------------------------------------------ */
typedef enum _NDIS_PARAMETER_TYPE {
    NdisParameterInteger = 0,
    NdisParameterHexInteger,
    NdisParameterString,
    NdisParameterMultiString,
    NdisParameterBinary
} NDIS_PARAMETER_TYPE, *PNDIS_PARAMETER_TYPE;

typedef struct {
    USHORT Length;
    PVOID  Buffer;
} BINARY_DATA;

typedef struct _NDIS_CONFIGURATION_PARAMETER {
    NDIS_PARAMETER_TYPE ParameterType;
    union {
        ULONG       IntegerData;
        NDIS_STRING StringData;
        BINARY_DATA BinaryData;
    } ParameterData;
} NDIS_CONFIGURATION_PARAMETER, *PNDIS_CONFIGURATION_PARAMETER;

/* ------------------------------------------------------------------ *
 * the miniport handlers and the characteristics structure
 *
 * The handler bitmap of the WfW header is gone: an NDIS 3.1/4.0 miniport hands
 * the wrapper a structure of function pointers, and which of them are present
 * is what the wrapper reads.  The 4.0 additions are ReturnPacket, SendPackets
 * and AllocateComplete.
 * ------------------------------------------------------------------ */
typedef BOOLEAN (*W_CHECK_FOR_HANG_HANDLER)(NDIS_HANDLE AdapterContext);
typedef void (*W_DISABLE_INTERRUPT_HANDLER)(NDIS_HANDLE AdapterContext);
typedef void (*W_ENABLE_INTERRUPT_HANDLER)(NDIS_HANDLE AdapterContext);
typedef void (*W_HALT_HANDLER)(NDIS_HANDLE AdapterContext);
typedef void (*W_HANDLE_INTERRUPT_HANDLER)(NDIS_HANDLE AdapterContext);

typedef NDIS_STATUS (*W_INITIALIZE_HANDLER)(PNDIS_STATUS OpenErrorStatus,
                                            PUINT SelectedMediumIndex,
                                            PNDIS_MEDIUM MediumArray,
                                            UINT MediumArraySize,
                                            NDIS_HANDLE AdapterContext,
                                            NDIS_HANDLE WrapperConfigurationContext);

typedef void (*W_ISR_HANDLER)(PBOOLEAN InterruptRecognized,
                              PBOOLEAN QueueMiniportHandleInterrupt,
                              NDIS_HANDLE AdapterContext);

typedef NDIS_STATUS (*W_QUERY_INFORMATION_HANDLER)(NDIS_HANDLE AdapterContext,
                                                   ULONG Oid,
                                                   PVOID InformationBuffer,
                                                   ULONG InformationBufferLength,
                                                   PULONG BytesWritten,
                                                   PULONG BytesNeeded);

typedef NDIS_STATUS (*W_RECONFIGURE_HANDLER)(PNDIS_STATUS OpenErrorStatus,
                                             NDIS_HANDLE AdapterContext,
                                             NDIS_HANDLE WrapperConfigurationContext);

typedef NDIS_STATUS (*W_RESET_HANDLER)(PBOOLEAN AddressingReset,
                                       NDIS_HANDLE AdapterContext);

typedef NDIS_STATUS (*W_SEND_HANDLER)(NDIS_HANDLE AdapterContext,
                                      PNDIS_PACKET Packet, UINT Flags);

typedef NDIS_STATUS (*W_SET_INFORMATION_HANDLER)(NDIS_HANDLE AdapterContext,
                                                 ULONG Oid,
                                                 PVOID InformationBuffer,
                                                 ULONG InformationBufferLength,
                                                 PULONG BytesRead,
                                                 PULONG BytesNeeded);

typedef NDIS_STATUS (*W_TRANSFER_DATA_HANDLER)(PNDIS_PACKET Packet,
                                               PUINT BytesTransferred,
                                               NDIS_HANDLE AdapterContext,
                                               NDIS_HANDLE ReceiveContext,
                                               UINT ByteOffset,
                                               UINT BytesToTransfer);

typedef void (*W_RETURN_PACKET_HANDLER)(NDIS_HANDLE AdapterContext,
                                        PNDIS_PACKET Packet);
typedef void (*W_SEND_PACKETS_HANDLER)(NDIS_HANDLE AdapterContext,
                                       PPNDIS_PACKET PacketArray,
                                       UINT NumberOfPackets);
typedef void (*W_ALLOCATE_COMPLETE_HANDLER)(NDIS_HANDLE AdapterContext,
                                            PVOID VirtualAddress,
                                            PNDIS_PHYSICAL_ADDRESS PhysicalAddress,
                                            ULONG Length, PVOID Context);

/* the NDIS 4.0 layout: the handler pointers in a fixed order, no bitmap */
typedef struct _NDIS_MINIPORT_CHARACTERISTICS {
    UCHAR MajorNdisVersion;
    UCHAR MinorNdisVersion;
    UINT  Reserved;
    W_CHECK_FOR_HANG_HANDLER      CheckForHangHandler;
    W_DISABLE_INTERRUPT_HANDLER   DisableInterruptHandler;
    W_ENABLE_INTERRUPT_HANDLER    EnableInterruptHandler;
    W_HALT_HANDLER                HaltHandler;
    W_HANDLE_INTERRUPT_HANDLER    HandleInterruptHandler;
    W_INITIALIZE_HANDLER          InitializeHandler;
    W_ISR_HANDLER                 ISRHandler;
    W_QUERY_INFORMATION_HANDLER   QueryInformationHandler;
    W_RECONFIGURE_HANDLER         ReconfigureHandler;
    W_RESET_HANDLER               ResetHandler;
    W_SEND_HANDLER                SendHandler;
    W_SET_INFORMATION_HANDLER     SetInformationHandler;
    W_TRANSFER_DATA_HANDLER       TransferDataHandler;
    W_RETURN_PACKET_HANDLER       ReturnPacketHandler;
    W_SEND_PACKETS_HANDLER        SendPacketsHandler;
    W_ALLOCATE_COMPLETE_HANDLER   AllocateCompleteHandler;
} NDIS_MINIPORT_CHARACTERISTICS, *PNDIS_MINIPORT_CHARACTERISTICS;

/* The timer object is opaque, and the wrapper writes into it, so it is given
 * a size that covers what Microsoft's NT-era structure needs (a KTIMER, a DPC
 * and four pointers - under 0x80 bytes) and then some.  Oversizing an opaque
 * block is safe; under-sizing it would be memory corruption. */
typedef union {
    UCHAR opaque[192];
    void *align8;
} NDIS_MINIPORT_TIMER, *PNDIS_MINIPORT_TIMER;

typedef void (*PNDIS_TIMER_FUNCTION)(PVOID SystemSpecific1, PVOID Context,
                                     PVOID SystemSpecific2,
                                     PVOID SystemSpecific3);

/* ------------------------------------------------------------------ *
 * OIDs this driver answers (the ones a protocol actually asks for)
 * ------------------------------------------------------------------ */
#define OID_GEN_SUPPORTED_LIST          0x00010101
#define OID_GEN_HARDWARE_STATUS         0x00010102
#define OID_GEN_MEDIA_SUPPORTED         0x00010103
#define OID_GEN_MEDIA_IN_USE            0x00010104
#define OID_GEN_MAXIMUM_LOOKAHEAD       0x00010105
#define OID_GEN_MAXIMUM_FRAME_SIZE      0x00010106
#define OID_GEN_LINK_SPEED              0x00010107
#define OID_GEN_TRANSMIT_BUFFER_SPACE   0x00010108
#define OID_GEN_RECEIVE_BUFFER_SPACE    0x00010109
#define OID_GEN_TRANSMIT_BLOCK_SIZE     0x0001010A
#define OID_GEN_RECEIVE_BLOCK_SIZE      0x0001010B
#define OID_GEN_VENDOR_ID               0x0001010C
#define OID_GEN_VENDOR_DESCRIPTION      0x0001010D
#define OID_GEN_CURRENT_PACKET_FILTER   0x0001010E
#define OID_GEN_CURRENT_LOOKAHEAD       0x0001010F
#define OID_GEN_DRIVER_VERSION          0x00010110
#define OID_GEN_MAXIMUM_TOTAL_SIZE      0x00010111
#define OID_GEN_PROTOCOL_OPTIONS        0x00010112
#define OID_GEN_MAC_OPTIONS             0x00010113
#define OID_GEN_MEDIA_CONNECT_STATUS    0x00010114
#define OID_GEN_MAXIMUM_SEND_PACKETS    0x00010115
#define OID_GEN_VENDOR_DRIVER_VERSION   0x00010116
#define OID_GEN_XMIT_OK                 0x00020101
#define OID_GEN_RCV_OK                  0x00020102
#define OID_GEN_XMIT_ERROR              0x00020103
#define OID_GEN_RCV_ERROR               0x00020104
#define OID_GEN_RCV_NO_BUFFER           0x00020105
#define OID_GEN_DIRECTED_FRAMES_XMIT    0x00020210
#define OID_GEN_DIRECTED_FRAMES_RCV     0x00020211
#define OID_802_3_PERMANENT_ADDRESS     0x01010101
#define OID_802_3_CURRENT_ADDRESS       0x01010102
#define OID_802_3_MULTICAST_LIST        0x01010103
#define OID_802_3_MAXIMUM_LIST_SIZE     0x01010104
#define OID_802_3_RCV_ERROR_ALIGNMENT   0x01020101
#define OID_802_3_XMIT_ONE_COLLISION    0x01020102
#define OID_802_3_XMIT_MORE_COLLISIONS  0x01020103
#define OID_802_3_XMIT_DEFERRED         0x01020201
#define OID_802_3_XMIT_MAX_COLLISIONS   0x01020202
#define OID_802_3_RCV_OVERRUN           0x01020203
#define OID_802_3_XMIT_UNDERRUN         0x01020204
#define OID_802_3_XMIT_HEARTBEAT_FAILURE 0x01020206
#define OID_802_3_XMIT_TIMES_CRS_LOST   0x01020207
#define OID_802_3_XMIT_LATE_COLLISIONS  0x01020208

#define NDIS_HARDWARE_STATUS_READY      0
#define NDIS_MAC_OPTION_COPY_LOOKAHEAD_DATA 0x00000001
#define NDIS_MAC_OPTION_TRANSFERS_NOT_PEND  0x00000004
#define NDIS_MAC_OPTION_NO_LOOPBACK         0x00000008
#define NDIS_MAC_OPTION_FULL_DUPLEX         0x00000010

/* ------------------------------------------------------------------ *
 * the services this driver imports from NDIS.SYS
 *
 * The list is in win9x/net/ndis9x.def (which is what generates the import
 * library) - one entry per call this file makes, and every one of them is a
 * name 9x's own NDIS.VXD resolves.
 * ------------------------------------------------------------------ */
void NdisInitializeWrapper(PNDIS_HANDLE WrapperHandle, PVOID SystemSpecific1,
                           PVOID SystemSpecific2, PVOID SystemSpecific3);
NDIS_STATUS NdisMRegisterMiniport(NDIS_HANDLE WrapperHandle,
                                  PNDIS_MINIPORT_CHARACTERISTICS Chars,
                                  UINT CharsLength);
void NdisTerminateWrapper(NDIS_HANDLE WrapperHandle, PVOID SystemSpecific);
void NdisMSetAttributesEx(NDIS_HANDLE AdapterHandle, NDIS_HANDLE AdapterContext,
                          UINT CheckForHangSeconds, ULONG AttributeFlags,
                          NDIS_INTERFACE_TYPE AdapterType);

void NdisOpenConfiguration(PNDIS_STATUS Status, PNDIS_HANDLE ConfigHandle,
                           NDIS_HANDLE WrapperConfigurationContext);
void NdisReadConfiguration(PNDIS_STATUS Status,
                           PNDIS_CONFIGURATION_PARAMETER *Parameter,
                           NDIS_HANDLE ConfigHandle, PNDIS_STRING Keyword,
                           NDIS_PARAMETER_TYPE Type);
void NdisCloseConfiguration(NDIS_HANDLE ConfigHandle);
void NdisReadNetworkAddress(PNDIS_STATUS Status, PVOID *NetworkAddress,
                            PUINT NetworkAddressLength,
                            NDIS_HANDLE ConfigHandle);

void NdisMAllocateSharedMemory(NDIS_HANDLE AdapterHandle, ULONG Length,
                               BOOLEAN Cached, PVOID *VirtualAddress,
                               PNDIS_PHYSICAL_ADDRESS PhysicalAddress);
void NdisMFreeSharedMemory(NDIS_HANDLE AdapterHandle, ULONG Length,
                           BOOLEAN Cached, PVOID VirtualAddress,
                           NDIS_PHYSICAL_ADDRESS PhysicalAddress);
void NdisAllocateMemory(PVOID *VirtualAddress, UINT Length, UINT MemoryFlags,
                        NDIS_PHYSICAL_ADDRESS HighestAcceptable);
void NdisFreeMemory(PVOID VirtualAddress, UINT Length, UINT MemoryFlags);

void NdisQueryBuffer(PNDIS_BUFFER Buffer, PVOID *VirtualAddress, PUINT Length);

void NdisMSendComplete(NDIS_HANDLE AdapterHandle, PNDIS_PACKET Packet,
                       NDIS_STATUS Status);
void NdisMIndicateStatus(NDIS_HANDLE AdapterHandle, NDIS_STATUS GeneralStatus,
                         PVOID StatusBuffer, UINT StatusBufferSize);
void NdisMIndicateStatusComplete(NDIS_HANDLE AdapterHandle);
void NdisWriteErrorLogEntry(NDIS_HANDLE AdapterHandle, ULONG ErrorCode,
                            ULONG NumberOfErrorValues, ...);

void NdisMInitializeTimer(PNDIS_MINIPORT_TIMER Timer, NDIS_HANDLE AdapterHandle,
                          PNDIS_TIMER_FUNCTION TimerFunction,
                          PVOID FunctionContext);
void NdisSetTimer(PNDIS_MINIPORT_TIMER Timer, UINT MillisecondsToDelay);
void NdisMCancelTimer(PNDIS_MINIPORT_TIMER Timer, PBOOLEAN TimerCancelled);

/* the Ethernet filter helpers: how a 9x miniport hands a received frame up */
void EthFilterDprIndicateReceive(PVOID Filter, NDIS_HANDLE MacReceiveContext,
                                 PCHAR Address, PVOID HeaderBuffer,
                                 UINT HeaderBufferSize, PVOID LookaheadBuffer,
                                 UINT LookaheadBufferSize, UINT PacketSize);
void EthFilterDprIndicateReceiveComplete(PVOID Filter);

/* The filter NDIS created for this adapter: the EthDB field of the wrapper's
 * miniport block.  The offset is an ABI fact of Windows 9x NDIS - every 9x
 * miniport on the 98 SE CD generates `push [handle+0xD8]` at each of its
 * indication call sites (tools/peimport.py shows it), so the same constant is
 * what all of them compile in. */
#define NDIS9X_ETHDB_OFFSET     0xD8
#define NDIS9X_ETH_FILTER(h)    (*(PVOID *)((UCHAR *)(h) + NDIS9X_ETHDB_OFFSET))

#endif /* NDIS4X_H */
