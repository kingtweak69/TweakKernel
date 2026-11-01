#pragma once

#include "tweak/types.h"

/* USB mass storage, Bulk-Only Transport with SCSI commands (M16): the parts
 * that need no hardware, so the host tests cover them. The transfers are in
 * kernel/drivers/xhci.c. */

typedef struct {
    u8 config;           /* bConfigurationValue */
    u8 iface;            /* bInterfaceNumber */
    u8 ep_in, ep_out;    /* endpoint addresses (0x8N, 0x0N) */
    u16 mps_in, mps_out;
    u8 burst_in, burst_out; /* SuperSpeed bMaxBurst, 0 otherwise */
} UsbStorageIface;

/* Finds a mass storage interface (class 8, subclass 6 SCSI transparent,
 * protocol 0x50 Bulk-Only) in alternate setting 0 with a bulk IN and a bulk
 * OUT endpoint. 1 found, 0 none, -1 malformed descriptors. */
int usb_parse_storage(const u8 *d, u32 len, UsbStorageIface *out);

#define USBSTOR_CBW_LEN 31u
#define USBSTOR_CSW_LEN 13u

/* Fills a Command Block Wrapper. `in`: the data stage goes to the host. */
void usbstor_cbw(u8 out[31], u32 tag, u32 data_len, int in, u8 lun, const u8 *cdb, u8 cdb_len);

/* Checks a Command Status Wrapper against `tag`: the SCSI status (0 good,
 * 1 failed, 2 phase error) and the residue, or -1 when it is not a valid
 * CSW for this command. */
int usbstor_csw(const u8 *csw, u32 len, u32 tag, u32 *residue);

/* SCSI command blocks. */
u8 scsi_inquiry(u8 cdb[16], u8 alloc);
u8 scsi_test_unit_ready(u8 cdb[16]);
u8 scsi_request_sense(u8 cdb[16], u8 alloc);
u8 scsi_read_capacity10(u8 cdb[16]);
u8 scsi_read_capacity16(u8 cdb[16]);
/* READ/WRITE(10) below 2^32 blocks and up to 65535 blocks, (16) otherwise. */
u8 scsi_rw(u8 cdb[16], int write, u64 lba, u32 blocks);
u8 scsi_sync_cache(u8 cdb[16]);

/* READ CAPACITY replies: block count and size. (10): 0 ok, 1 "use (16)"
 * (the last LBA is 0xFFFFFFFF), -1 malformed. */
int scsi_capacity10(const u8 *r, u32 len, u64 *blocks, u32 *block_size);
int scsi_capacity16(const u8 *r, u32 len, u64 *blocks, u32 *block_size);

/* Sense data: the sense key (0..15), or -1. */
int scsi_sense_key(const u8 *r, u32 len);
