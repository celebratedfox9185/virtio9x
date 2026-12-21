/*
 * pkttest.c - find the packet driver, talk to it, and prove it moves frames.
 *
 * This is a *client* of VNET.SYS: it does what a TCP/IP stack does on start
 * up - locate the driver by scanning the interrupt vectors for the
 * "PKT DRVR" signature, ask it who it is (driver_info), open a handle for
 * ARP (access_type), read the hardware address (get_address), send one ARP
 * request (send_pkt) and wait for the answer, which arrives through the
 * receiver upcall the driver makes from its INT 0x1C poll.
 *
 * Output goes to COM1 so a headless run can be checked from the log:
 *
 *   PKT: driver at int 0x60 = 0290:0012
 *   PKT: version 1.9 class 1 type 00FF
 *   PKT: handle 1, mac 52:54:00:12:34:56
 *   PKT: sent 42 byte ARP request for 10.0.2.2
 *   PKT: received 64 bytes, ARP reply from 10.0.2.2
 *   PKTRESULT info=1 mac=1 send=1 rx=1
 */
#include "v9x.h"
#include "virtio.h"

typedef struct {
    u16 ax, bx, cx, dx, si, di, es, flags;
} dregs;

void __cdecl dos_int60(dregs *frame);

/* from pkttest.asm: the receive buffer and its state live in its code
 * segment, so they are read through accessors (in a .EXE our DS is DGROUP,
 * which is not the code segment) */
extern void __cdecl pkt_receiver(void);
extern u8   __cdecl rxbuf_got(void);
extern u16  __cdecl rxbuf_len(void);
extern u16  __cdecl rxbuf_calls(void);
extern u8   __cdecl rxbuf_byte(u16 i);
extern void __cdecl rxbuf_clear(void);
#define RXBUF_SIZE 1600          /* matches pkttest.asm */

u16 my_ds;

static u8 arp_type[2] = { 0x08, 0x06 };

static int find_driver(void)
{
    u16 vec;

    for (vec = 0x60; vec <= 0x80; vec++) {
        u16 seg = 0, off = 0;
        u32 p;
        u16 i;
        static const char sig[8] = { 'P','K','T',' ','D','R','V','R' };

        dos_getvect(vec, &seg, &off);
        if (!seg || !off)
            continue;
        p = phys_of(seg, (u16)(off + 3));
        for (i = 0; i < 8; i++)
            if (lin_getb(p + i) != (u8)sig[i])
                break;
        if (i == 8) {
            dbg_puts("PKT: driver at int 0x");
            dbg_hex8((u8)vec);
            dbg_puts(" = ");
            dbg_hex16(seg);
            dbg_putc(':');
            dbg_hex16(off);
            dbg_nl();
            return (int)vec;
        }
    }
    return -1;
}

/* build an ARP request: who has target_ip? tell our mac/ip */
static u16 build_arp(u8 *f, const u8 *mac, const u8 *our_ip, const u8 *their_ip)
{
    static const u8 bcast[6] = { 0xFF,0xFF,0xFF,0xFF,0xFF,0xFF };
    u16 i;

    for (i = 0; i < 6; i++) f[i] = bcast[i];
    for (i = 0; i < 6; i++) f[6 + i] = mac[i];
    f[12] = 0x08; f[13] = 0x06;             /* ARP */
    f[14] = 0x00; f[15] = 0x01;             /* Ethernet */
    f[16] = 0x08; f[17] = 0x00;             /* IPv4 */
    f[18] = 6;                              /* hw len */
    f[19] = 4;                              /* proto len */
    f[20] = 0x00; f[21] = 0x01;             /* request */
    for (i = 0; i < 6; i++) f[22 + i] = mac[i];
    for (i = 0; i < 4; i++) f[28 + i] = our_ip[i];
    for (i = 0; i < 6; i++) f[32 + i] = 0;
    for (i = 0; i < 4; i++) f[38 + i] = their_ip[i];
    return 42;
}

int main(void)
{
    dregs f;
    int vec, ok_info = 0, ok_mac = 0, ok_send = 0, ok_rx = 0;
    u8 frame[80];
    u16 handle = 0, len, i;
    u8 mac[6];
    static const u8 our_ip[4] = { 10, 0, 2, 15 };
    static const u8 their_ip[4] = { 10, 0, 2, 2 };
    u32 start;

    my_ds = seg_ds();
    dbg_setup(0x3F8);

    vec = find_driver();
    if (vec < 0) {
        dbg_puts("PKT: no packet driver found\nPKTRESULT info=0 mac=0 send=0 rx=0\n");
        return 1;
    }

    /* --- driver_info --- */
    zero_bytes(&f, (u16)sizeof(f));
    f.ax = 0x01FF;
    dos_int60(&f);
    if (!(f.flags & 1)) {
        dbg_puts("PKT: version ");
        dbg_dec((f.bx >> 8) & 0xFF);
        dbg_putc('.');
        dbg_dec(f.bx & 0xFF);
        dbg_puts(" class ");
        dbg_dec((f.cx >> 8) & 0xFF);
        dbg_puts(" type ");
        dbg_hex16(f.dx);
        dbg_puts(" func ");
        dbg_dec(f.ax & 0xFF);
        dbg_nl();
        ok_info = 1;
    } else {
        dbg_puts("PKT: driver_info failed, dh=");
        dbg_hex8((u8)(f.dx >> 8));
        dbg_nl();
    }

    /* --- access_type: class 1, our type, ARP, receiver in pkttest.asm --- */
    zero_bytes(&f, (u16)sizeof(f));
    f.ax = 0x0201;                       /* AH=2, AL=class 1 */
    f.bx = 0x00FF;                       /* interface type */
    f.dx = 0;                            /* interface number */
    f.si = (u16)(u32)arp_type;           /* ethertype, network order */
    f.cx = 2;                            /* typelen */
    f.es = seg_cs();                  /* the receiver is code, not DGROUP */
    f.di = (u16)(u32)pkt_receiver;
    dos_int60(&f);
    if (f.flags & 1) {
        dbg_puts("PKT: access_type failed, dh=");
        dbg_hex8((u8)(f.dx >> 8));
        dbg_nl();
    } else {
        handle = f.ax;
        dbg_puts("PKT: handle ");
        dbg_dec(handle);
        dbg_nl();
    }

    /* --- get_address --- */
    if (handle) {
        zero_bytes(&f, (u16)sizeof(f));
        f.ax = 0x0600;
        f.bx = handle;
        f.es = my_ds;
        f.di = (u16)(u32)mac;
        f.cx = 6;
        dos_int60(&f);
        if (!(f.flags & 1) && f.cx >= 6) {
            dbg_puts("PKT: mac ");
            for (i = 0; i < 6; i++) {
                dbg_hex8(mac[i]);
                if (i < 5) dbg_putc(':');
            }
            dbg_nl();
            ok_mac = 1;
        }
    }

    /* --- send the ARP request --- */
    if (ok_mac) {
        len = build_arp(frame, mac, our_ip, their_ip);
        zero_bytes(&f, (u16)sizeof(f));
        f.ax = 0x0400;
        f.si = (u16)(u32)frame;
        f.cx = len;
        dos_int60(&f);
        if (!(f.flags & 1)) {
            dbg_puts("PKT: sent ");
            dbg_dec(len);
            dbg_puts(" byte ARP request for 10.0.2.2\n");
            ok_send = 1;
        } else {
            dbg_puts("PKT: send_pkt failed, dh=");
            dbg_hex8((u8)(f.dx >> 8));
            dbg_nl();
        }
    }

    /* --- wait for the reply (the driver polls on the timer tick) --- */
    if (ok_send) {
        start = ticks();
        while (!ms_expired(start, 3000)) {
            if (rxbuf_got()) {
                u16 n = rxbuf_len();
                if (n > RXBUF_SIZE) n = RXBUF_SIZE;
                dbg_puts("PKT: received ");
                dbg_dec(n);
                dbg_puts(" bytes");
                if (n >= 42 && rxbuf_byte(12) == 0x08 && rxbuf_byte(13) == 0x06) {
                    u16 op = (u16)(((u16)rxbuf_byte(20) << 8) | (u16)rxbuf_byte(21));
                    dbg_puts(", ARP op=");
                    dbg_dec(op);
                    dbg_puts(" from ");
                    for (i = 0; i < 4; i++) {
                        dbg_dec(rxbuf_byte((u16)(28 + i)));
                        if (i < 3) dbg_putc('.');
                    }
                    if (op == 2)
                        ok_rx = 1;
                }
                dbg_nl();
                break;
            }
        }
        dbg_puts("PKT: receiver calls ");
        dbg_dec(rxbuf_calls());
        dbg_nl();
    }

    dbg_puts("PKTRESULT info=");
    dbg_dec(ok_info);
    dbg_puts(" mac=");
    dbg_dec(ok_mac);
    dbg_puts(" send=");
    dbg_dec(ok_send);
    dbg_puts(" rx=");
    dbg_dec(ok_rx);
    dbg_nl();
    return ok_rx ? 0 : 1;
}
