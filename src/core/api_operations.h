#pragma once
#define ASB_FILE_BATCH_MAX 128
#define ASB_GRID_MAX_PANES 32
#define ASB_NOT_IMPLEMENTED 120
#define ASB_USB_UNAVAILABLE 0x20001000u
#define ASB_USB_CAPTURE_FAILED 0x20001001u
#define ASB_USB_DRIVE_BUSY 0x20001002u
#define ASB_USB_MANUAL_EJECT 0x20001003u
#define ASB_USB_AGENT_REQUIRED 0x20001004u
#define ASB_USB_NOT_READY 0x20001005u
#define ASB_USB_SESSION_ENDED 0x20001006u
#define ASB_USB_AGENT_REQUIRED_MESSAGE "USB storage needs the updated guest agent. Wait for the VM to start or upgrade its guest tools."
#define ASB_USB_DRIVE_BUSY_MESSAGE "Close files on this USB drive before connecting it to the VM."
#define ASB_MIC_CHUNK_BASE64 64000
#define ASB_MIC_CHUNK_BYTES (ASB_MIC_CHUNK_BASE64 / 4 * 3)
const char *asb_api_operations_json(void);
