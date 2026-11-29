/*
 * SAE J2534-1 v04.04 (+ the J2534-2 bits the MongoosePro GM II uses).
 *
 * ABI: every J2534 "unsigned long" is 32 bits, as on Windows and as the
 * ~/.passthru/<name>.json driver convention expects (goj2534, Macchina M2,
 * OpenVehicleDiag). A host built against 64-bit longs needs a shim.
 * On Windows the exports are __stdcall, linked with --kill-at so the names
 * carry no @N suffix.
 */
#ifndef J2534_H
#define J2534_H

#include <stdint.h>

#define PASSTHRU_MSG_DATA_SIZE 4128

typedef struct {
	uint32_t ProtocolID;
	uint32_t RxStatus;
	uint32_t TxFlags;
	uint32_t Timestamp; /* microseconds */
	uint32_t DataSize;
	uint32_t ExtraDataIndex;
	uint8_t Data[PASSTHRU_MSG_DATA_SIZE];
} PASSTHRU_MSG;

typedef struct {
	uint32_t Parameter;
	uint32_t Value;
} SCONFIG;

typedef struct {
	uint32_t NumOfParams;
	SCONFIG *ConfigPtr;
} SCONFIG_LIST;

typedef struct {
	uint32_t NumOfBytes;
	uint8_t *BytePtr;
} SBYTE_ARRAY;

/* ProtocolID */
#define J1850VPW 0x01
#define J1850PWM 0x02
#define ISO9141 0x03
#define ISO14230 0x04
#define CAN 0x05
#define ISO15765 0x06
#define SCI_A_ENGINE 0x07
#define SCI_A_TRANS 0x08
#define SCI_B_ENGINE 0x09
#define SCI_B_TRANS 0x0A
#define J1850VPW_PS 0x8000
#define J1850PWM_PS 0x8001
#define ISO9141_PS 0x8002
#define ISO14230_PS 0x8003
#define CAN_PS 0x8004
#define ISO15765_PS 0x8005
#define J2610_PS 0x8006
#define SW_ISO15765_PS 0x8007
#define SW_CAN_PS 0x8008
#define GM_UART_PS 0x8009

/* Return codes */
#define STATUS_NOERROR 0x00
#define ERR_NOT_SUPPORTED 0x01
#define ERR_INVALID_CHANNEL_ID 0x02
#define ERR_INVALID_PROTOCOL_ID 0x03
#define ERR_NULL_PARAMETER 0x04
#define ERR_INVALID_IOCTL_VALUE 0x05
#define ERR_INVALID_FLAGS 0x06
#define ERR_FAILED 0x07
#define ERR_DEVICE_NOT_CONNECTED 0x08
#define ERR_TIMEOUT 0x09
#define ERR_INVALID_MSG 0x0A
#define ERR_INVALID_TIME_INTERVAL 0x0B
#define ERR_EXCEEDED_LIMIT 0x0C
#define ERR_INVALID_MSG_ID 0x0D
#define ERR_DEVICE_IN_USE 0x0E
#define ERR_INVALID_IOCTL_ID 0x0F
#define ERR_BUFFER_EMPTY 0x10
#define ERR_BUFFER_FULL 0x11
#define ERR_BUFFER_OVERFLOW 0x12
#define ERR_PIN_INVALID 0x13
#define ERR_CHANNEL_IN_USE 0x14
#define ERR_MSG_PROTOCOL_ID 0x15
#define ERR_INVALID_FILTER_ID 0x16
#define ERR_NO_FLOW_CONTROL 0x17
#define ERR_NOT_UNIQUE 0x18
#define ERR_INVALID_BAUDRATE 0x19
#define ERR_INVALID_DEVICE_ID 0x1A

/* Connect flags */
#define CAN_29BIT_ID 0x0100
#define ISO9141_NO_CHECKSUM 0x0200
#define CAN_ID_BOTH 0x0800
#define ISO9141_K_LINE_ONLY 0x1000

/* RxStatus */
#define TX_MSG_TYPE 0x0001
#define START_OF_MESSAGE 0x0002
#define ISO15765_FIRST_FRAME 0x0002
#define RX_BREAK 0x0004
#define TX_INDICATION 0x0008
#define TX_DONE 0x0008
#define ISO15765_PADDING_ERROR 0x0010
#define ISO15765_ADDR_TYPE 0x0080
#define SW_CAN_HV_RX 0x00010000
#define SW_CAN_HS_RX 0x00020000
#define SW_CAN_NS_RX 0x00040000

/* TxFlags */
#define ISO15765_FRAME_PAD 0x0040
#define WAIT_P3_MIN_ONLY 0x0200
#define SW_CAN_HV_TX 0x0400
#define SCI_MODE 0x400000
#define SCI_TX_VOLTAGE 0x800000

/* Filter types */
#define PASS_FILTER 1
#define BLOCK_FILTER 2
#define FLOW_CONTROL_FILTER 3

/* Programming voltage */
#define SHORT_TO_GROUND 0xFFFFFFFE
#define VOLTAGE_OFF 0xFFFFFFFF

/* Ioctl IDs */
#define GET_CONFIG 0x01
#define SET_CONFIG 0x02
#define READ_VBATT 0x03
#define FIVE_BAUD_INIT 0x04
#define FAST_INIT 0x05
#define CLEAR_TX_BUFFER 0x07
#define CLEAR_RX_BUFFER 0x08
#define CLEAR_PERIODIC_MSGS 0x09
#define CLEAR_MSG_FILTERS 0x0A
#define CLEAR_FUNCT_MSG_LOOKUP_TABLE 0x0B
#define ADD_TO_FUNCT_MSG_LOOKUP_TABLE 0x0C
#define DELETE_FROM_FUNCT_MSG_LOOKUP_TABLE 0x0D
#define READ_PROG_VOLTAGE 0x0E
#define SW_CAN_HS 0x8000
#define SW_CAN_NS 0x8001
#define SET_POLL_RESPONSE 0x8002
#define BECOME_MASTER 0x8003

/* Config parameters */
#define DATA_RATE 0x01
#define LOOPBACK 0x03
#define NODE_ADDRESS 0x04
#define NETWORK_LINE 0x05
#define P1_MIN 0x06
#define P1_MAX 0x07
#define P2_MIN 0x08
#define P2_MAX 0x09
#define P3_MIN 0x0A
#define P3_MAX 0x0B
#define P4_MIN 0x0C
#define P4_MAX 0x0D
#define W1 0x0E
#define W2 0x0F
#define W3 0x10
#define W4 0x11
#define W5 0x12
#define TIDLE 0x13
#define TINIL 0x14
#define TWUP 0x15
#define PARITY 0x16
#define BIT_SAMPLE_POINT 0x17
#define SYNC_JUMP_WIDTH 0x18
#define W0 0x19
#define T1_MAX 0x1A
#define T2_MAX 0x1B
#define T4_MAX 0x1C
#define T5_MAX 0x1D
#define ISO15765_BS 0x1E
#define ISO15765_STMIN 0x1F
#define DATA_BITS 0x20
#define FIVE_BAUD_MOD 0x21
#define BS_TX 0x22
#define STMIN_TX 0x23
#define T3_MAX 0x24
#define ISO15765_WFT_MAX 0x25
#define CAN_MIXED_FORMAT 0x8000
#define J1962_PINS 0x8001
#define SW_CAN_HS_DATA_RATE 0x8010
#define SW_CAN_SPEEDCHANGE_ENABLE 0x8011
#define SW_CAN_RES_SWITCH 0x8012

#ifdef _WIN32
#define J2534_API __declspec(dllexport) __stdcall
#else
#define J2534_API __attribute__((visibility("default")))
#endif

J2534_API int32_t PassThruOpen(void *pName, uint32_t *pDeviceID);
J2534_API int32_t PassThruClose(uint32_t DeviceID);
J2534_API int32_t PassThruConnect(uint32_t DeviceID, uint32_t ProtocolID, uint32_t Flags, uint32_t BaudRate, uint32_t *pChannelID);
J2534_API int32_t PassThruDisconnect(uint32_t ChannelID);
J2534_API int32_t PassThruReadMsgs(uint32_t ChannelID, PASSTHRU_MSG *pMsg, uint32_t *pNumMsgs, uint32_t Timeout);
J2534_API int32_t PassThruWriteMsgs(uint32_t ChannelID, PASSTHRU_MSG *pMsg, uint32_t *pNumMsgs, uint32_t Timeout);
J2534_API int32_t PassThruStartPeriodicMsg(uint32_t ChannelID, PASSTHRU_MSG *pMsg, uint32_t *pMsgID, uint32_t TimeInterval);
J2534_API int32_t PassThruStopPeriodicMsg(uint32_t ChannelID, uint32_t MsgID);
J2534_API int32_t PassThruStartMsgFilter(uint32_t ChannelID, uint32_t FilterType, PASSTHRU_MSG *pMaskMsg, PASSTHRU_MSG *pPatternMsg, PASSTHRU_MSG *pFlowControlMsg, uint32_t *pFilterID);
J2534_API int32_t PassThruStopMsgFilter(uint32_t ChannelID, uint32_t FilterID);
J2534_API int32_t PassThruSetProgrammingVoltage(uint32_t DeviceID, uint32_t PinNumber, uint32_t Voltage);
J2534_API int32_t PassThruReadVersion(uint32_t DeviceID, char *pFirmwareVersion, char *pDllVersion, char *pApiVersion);
J2534_API int32_t PassThruGetLastError(char *pErrorDescription);
J2534_API int32_t PassThruIoctl(uint32_t ChannelID, uint32_t IoctlID, void *pInput, void *pOutput);

#endif
