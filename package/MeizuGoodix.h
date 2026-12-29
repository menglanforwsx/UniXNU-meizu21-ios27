/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Meizu M2461 Berlin-D SPI protocol core. No firmware upload or flash writes.
 * Controller facts: phone FDT (goodix,brl-d-m2461), Goodix Berlin wire layout.
 * Platform supplies one complete mode-0 SPI transaction and native HID events.
 */
#ifndef MEIZU_GOODIX_H
#define MEIZU_GOODIX_H
#include <stdint.h>
#include <stddef.h>
#define MG_CONTACTS 10
/* Meizu OEM goodix_ts.ko input_set_abs_params uses panel_max * 10. */
#define MG_COORDINATE_SCALE 10
#define MG_BUFFER 2048
#define MG_BUS_READ 101
#define MG_BUS_ACK 105
struct mg_event { unsigned id, down, x, y; };
struct mg_bus {
    void *context;
    int (*transfer)(void *,const uint8_t *,uint8_t *,unsigned);
    void (*event)(void *,const struct mg_event *);
};
struct mg_touch {
    struct mg_bus bus;
    uint32_t report_address, command_address;
    uint16_t active, x[MG_CONTACTS], y[MG_CONTACTS];
    uint8_t tx[MG_BUFFER+8], rx[MG_BUFFER+8], info[MG_BUFFER];
    unsigned frames, events, bad;
    unsigned max_x, max_y, head_len, point_len, last_error, last_size;
    uint8_t last_frame[8+8*MG_CONTACTS+2];
};
static inline unsigned mg_u16(const uint8_t *p) {return p[0]|(unsigned)p[1]<<8;}
static inline uint32_t mg_u32(const uint8_t *p) {return mg_u16(p)|(uint32_t)mg_u16(p+2)<<16;}
static inline int mg_sum(const uint8_t *p,unsigned n) {
    if(n<2)return 0;
    unsigned sum=0;for(unsigned i=0;i<n-2;i++)sum+=p[i];
    return (sum&65535)==mg_u16(p+n-2);
}
static inline void mg_address(uint8_t *p,uint8_t op,uint32_t address) {
    p[0]=op;for(unsigned i=0;i<4;i++)p[i+1]=(uint8_t)(address>>(24-8*i));
}
static inline int mg_read(struct mg_touch *t,uint32_t address,uint8_t *out,unsigned bytes) {
    if(!bytes || bytes>MG_BUFFER)return 1;
    mg_address(t->tx,0xf1,address);
    for(unsigned i=5;i<8;i++)t->tx[i]=0xff;
    for(unsigned i=8;i<bytes+8;i++)t->tx[i]=0;
    if(t->bus.transfer(t->bus.context,t->tx,t->rx,bytes+8))return 2;
    for(unsigned i=0;i<bytes;i++)out[i]=t->rx[i+8];return 0;
}
static inline int mg_ack(struct mg_touch *t) {
    mg_address(t->tx,0xf0,t->report_address);t->tx[5]=0;
    return t->bus.transfer(t->bus.context,t->tx,0,6);
}
static inline int mg_probe(struct mg_touch *t) {
    uint8_t version[28],size[2];
    if(mg_read(t,0x10014,version,28) || !mg_sum(version,28))return 1;
    unsigned present=0;for(unsigned i=0;i<26;i++)if(version[i]!=0 && version[i]!=255)present++;
    if(!present)return 2;
    if(mg_read(t,0x10070,size,2))return 3;
    unsigned n=mg_u16(size);
    if(n<40 || n>MG_BUFFER || mg_read(t,0x10070,t->info,n) || !mg_sum(t->info,n))return 4;
    unsigned at=32;
    for(unsigned i=0;i<5;i++) {if(at>=n-2)return 5;at+=1+2*t->info[at];}
    if(at+56>n-2)return 6;
    t->command_address=mg_u32(t->info+at);
    t->report_address=mg_u32(t->info+at+44);
    t->head_len=mg_u16(t->info+at+48);
    t->point_len=mg_u16(t->info+at+50);
    t->max_x=mg_u16(t->info+at+52);
    t->max_y=mg_u16(t->info+at+54);
    if(t->head_len!=8 || t->point_len!=8)return 8;
    if(!t->max_x || !t->max_y)return 9;
    return t->report_address?0:7;
}
/* Validate the complete frame before publishing any contacts or mutating state.
 * Meizu wire coordinates use 10 units/pixel; native HID uses 1080x2340 pixels.
 */
static inline int mg_frame(struct mg_touch *t,const uint8_t *p,unsigned size) {
    if(size<8 || !mg_sum(p,8))return 1;
    if(!(p[0]&0x80))return 2;
    unsigned count=p[2]&15;
    if(count>MG_CONTACTS || size<8+count*8+(count?2:0))return 3;
    if(count && !mg_sum(p+8,count*8+2))return 4;
    uint16_t active=0,x[MG_CONTACTS]={0},y[MG_CONTACTS]={0},seen=0;
    for(unsigned i=0;i<count;i++) {
        const uint8_t *r=p+8+i*8;unsigned id=r[0]>>4,kind=r[0]&15;
        if(kind!=2)continue; /* Goodix POINT_TYPE_FINGER; pen/key records are not fingers. */
        if(id>=MG_CONTACTS || (seen&(1u<<id)))return 5;
        seen|=(uint16_t)(1u<<id);
        unsigned px=mg_u16(r+2),py=mg_u16(r+4);
        unsigned raw_max_x=t->max_x*MG_COORDINATE_SCALE,raw_max_y=t->max_y*MG_COORDINATE_SCALE;
        if(px>raw_max_x || py>raw_max_y)return 6;
        px=(uint32_t)px*1080/raw_max_x;py=(uint32_t)py*2340/raw_max_y;
        active|=(uint16_t)(1u<<id);x[id]=(uint16_t)(px==1080?1079:px);y[id]=(uint16_t)(py==2340?2339:py);
    }
    for(unsigned id=0;id<MG_CONTACTS;id++) {
        unsigned bit=1u<<id;if(!((t->active|active)&bit))continue;
        struct mg_event e={id,!!(active&bit),active&bit?x[id]:t->x[id],active&bit?y[id]:t->y[id]};
        t->bus.event(t->bus.context,&e);t->events++;
    }
    t->active=active;
    for(unsigned i=0;i<MG_CONTACTS;i++){t->x[i]=x[i];t->y[i]=y[i];}
    t->frames++;return 0;
}
static inline int mg_poll(struct mg_touch *t) {
    /* One CS transaction snapshots header and contacts together, as the vendor
     * event handler does. ACK only after the complete snapshot is available. */
    uint8_t *frame=t->last_frame;t->last_size=sizeof(t->last_frame);
    if(mg_read(t,t->report_address,frame,t->last_size))return MG_BUS_READ;
    if(!frame[0])return 0;
    if(mg_ack(t))return MG_BUS_ACK;
    if(!mg_sum(frame,8)){t->bad++;return 2;}
    if(!(frame[0]&0x80))return 0;
    unsigned count=frame[2]&15;
    if(count>MG_CONTACTS){t->bad++;return 3;}
    int error=mg_frame(t,frame,t->last_size);if(error)t->bad++;return error;
}
#endif
