/*
 * dosdev.h - the DOS installable device driver interface.
 *
 * Everything here is defined by offsets rather than by C structs, because the
 * request header is a far (segment:offset) object owned by DOS and we never
 * want a packing rule to decide where a field ends up.  Offsets and meanings
 * follow the MS-DOS technical reference and were checked against the FreeDOS
 * kernel's driver interface (kernel/main.c, kernel/dsk.c, kernel/blockio.c).
 */
#ifndef DOSDEV_H
#define DOSDEV_H

/* ---- attributes in the device header ---------------------------------- */
#define DEV_ATTR_CHAR       0x8000
#define DEV_ATTR_IOCTL      0x4000
#define DEV_ATTR_BLDFAT     0x2000
#define DEV_ATTR_REMOTE     0x1000
#define DEV_ATTR_OPCLOSE    0x0800      /* open/close/removable supported */
#define DEV_ATTR_QRYIOCTL   0x0080
#define DEV_ATTR_GENIOCTL   0x0040
#define DEV_ATTR_RAW        0x0400
#define DEV_ATTR_FASTCON    0x0010
#define DEV_ATTR_CLOCK      0x0008
#define DEV_ATTR_NUL        0x0004
#define DEV_ATTR_CONOUT     0x0002
#define DEV_ATTR_CONIN      0x0001

/* ---- request header commands ------------------------------------------ */
#define CMD_INIT            0x00
#define CMD_MEDIACHK        0x01
#define CMD_BLDBPB          0x02
#define CMD_IOCTLIN         0x03
#define CMD_INPUT           0x04
#define CMD_NDREAD          0x05
#define CMD_ISTAT           0x06
#define CMD_IFLUSH          0x07
#define CMD_OUTPUT          0x08
#define CMD_OUTVFY          0x09
#define CMD_OSTAT           0x0A
#define CMD_OFLUSH          0x0B
#define CMD_IOCTLOUT        0x0C
#define CMD_OPEN            0x0D
#define CMD_CLOSE           0x0E
#define CMD_REMMEDIA        0x0F
#define CMD_OUB             0x10
#define CMD_GENIOCTL        0x13
#define CMD_GETLDEV         0x17
#define CMD_SETLDEV         0x18
#define CMD_IOCTLQRY        0x19

/* ---- status word ------------------------------------------------------ */
#define ST_ERROR            0x8000
#define ST_BUSY             0x0200
#define ST_DONE             0x0100
#define ST_ERRMASK          0x00FF

/* ---- error codes (status & ST_ERRMASK) -------------------------------- */
#define E_WRPRT             0x00
#define E_UNIT              0x01
#define E_NOTRDY            0x02
#define E_CMD               0x03
#define E_CRC               0x04
#define E_LENGTH            0x05
#define E_SEEK              0x06
#define E_MEDIA             0x07
#define E_NOTFND            0x08
#define E_PAPER             0x09
#define E_WRITE             0x0A
#define E_READ              0x0B
#define E_FAILURE           0x0C

/* ---- media check return codes ---------------------------------------- */
#define M_CHANGED           (-1)
#define M_DONT_KNOW         0
#define M_NOT_CHANGED       1

/* ---- request header offsets ------------------------------------------ */
#define RH_LEN              0x00        /* u8  length of the packet */
#define RH_UNIT             0x01        /* u8  unit code */
#define RH_CMD              0x02        /* u8  command code */
#define RH_STATUS           0x03        /* u16 status */
#define RH_RESERVED         0x05        /* 8 bytes DOS keeps for itself */

/* init (command 0) response, and the input DOS passes in */
#define RH_NUNITS           0x0D        /* u8  out: number of units */
#define RH_ENDADDR          0x0E        /* far out: end of resident code */
#define RH_BPBLIST          0x12        /* far out: array of BPB pointers */
#define RH_FIRSTUNIT        0x16        /* u8  in: first drive number DOS
                                              would give us; out on DOS 4+:
                                              the drive letter (0 = A) */

/* media check (command 1): the media descriptor comes in at RH_MEDDESC and
 * the answer goes out at RH_MEDRET */
#define RH_MEDDESC          0x0D        /* u8  in: media descriptor byte */
#define RH_MEDRET           0x0E        /* u8  out: -1 changed, 0 unknown, 1 not */

/* build BPB (command 2) */
#define RH_BPFAT            0x0E        /* far in: pointer to the boot sector */
#define RH_BPPTR            0x12        /* far out: pointer to our BPB */

/* read/write (commands 4, 8, 9) */
#define RH_XFER             0x0E        /* far in: transfer address */
#define RH_COUNT            0x12        /* u16 in/out: sectors */
#define RH_START            0x14        /* u16 in: first sector, or 0xFFFF */
#define RH_VOLID            0x16        /* far in (DOS 4+): volume serial */
#define RH_HUGE             0x1A        /* u32 in (DOS 4+): 32-bit sector */
#define RH_HUGECOUNT        0xFFFF

/* generic IOCTL (command 0x13) */
#define RH_GCAT             0x0D        /* u8  category */
#define RH_GFUN             0x0E        /* u8  function */
#define RH_GSI              0x0F        /* u16 contents of SI */
#define RH_GDI              0x11        /* u16 contents of DI */
#define RH_GPARM            0x13        /* far pointer to the parameter block */

/* ---- the BPB a block driver hands to DOS ------------------------------
 * DOS copies this into a DPB of its own, so these 25 bytes have to be laid
 * out exactly like the BPB fields of a boot sector starting at offset 11.
 * It is kept as a byte array plus offsets so that no compiler alignment
 * rule can ever move a field: the driver only ever copies the 25 bytes out
 * of the partition's boot sector (same layout, same order) and reads two
 * fields back.
 * ---------------------------------------------------------------------- */
#define BPB_LEN                     25
#define BPB_BYTES_PER_SECTOR        0       /* u16 */
#define BPB_SECTORS_PER_CLUSTER     2       /* u8  */
#define BPB_RESERVED_SECTORS        3       /* u16 */
#define BPB_NUM_FATS                5       /* u8  */
#define BPB_ROOT_ENTRIES            6       /* u16 */
#define BPB_TOTAL_SECTORS16         8       /* u16 */
#define BPB_MEDIA_DESC              10      /* u8  */
#define BPB_SECTORS_PER_FAT         11      /* u16 */
#define BPB_SECTORS_PER_TRACK       13      /* u16 */
#define BPB_HEADS                   15      /* u16 */
#define BPB_HIDDEN_SECTORS          17      /* u32 */
#define BPB_TOTAL_SECTORS32         21      /* u32 */

/* far pointer as DOS sees it (offset first, then segment) */
typedef struct {
    u16 off;
    u16 seg;
} dosptr;

#endif /* DOSDEV_H */
