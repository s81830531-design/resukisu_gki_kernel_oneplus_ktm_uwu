/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef KTM_SCX_MEMA_LEASE_H
#define KTM_SCX_MEMA_LEASE_H
#ifdef KTM_SCX_HOST_TEST
#include <stddef.h>
#else
#include <linux/types.h>
#endif
struct ktm_scx_mema_request { u64 sequence; u32 khz, ttl_ms; bool floor_only; };
struct ktm_scx_mema_lease { u64 sequence, deadline_ns; u32 khz; bool floor_only; };
/* Separate KTM transport, NOT an emulation of an original OPLUS ioctl.
 * Three numbers, optionally prefixed by P for presentation-only floor demand.
 * Bounded by sysfs count; no negative wrapping.
 */
static inline bool ktm_scx_mema_parse(const char *text, size_t count,
                                     struct ktm_scx_mema_request *out)
{
    u64 values[3] = {0};
    size_t p=0;
    unsigned i;
    bool floor_only = false;
    if (!text || !out || !count || count>96) return false;
    /* P marks presentation-only demand: it may lift, never suppress base. */
    if (count >= 2 && text[0] == 'P' && text[1] == ' ') {
        floor_only = true; p = 2;
    }
    for (i=0;i<3;i++) {
        size_t start=p;
        while (p<count && text[p]>='0' && text[p]<='9') {
            unsigned digit=text[p++]-'0';
            if (values[i]>(~(u64)0-digit)/10) return false;
            values[i]=values[i]*10+digit;
        }
        if (p==start) return false;
        if (i<2 && (p>=count || text[p++]!=' ')) return false;
    }
    if (p<count && text[p]=='\n') p++;
    if (p!=count || !values[0] || values[1]>~(u32)0 || values[2]>~(u32)0) return false;
    if (values[1] ? (values[2]<10 || values[2]>250) : values[2]!=0) return false;
    *out=(struct ktm_scx_mema_request){values[0],(u32)values[1],(u32)values[2],floor_only};
    return true;
}
static inline bool ktm_scx_mema_accept(struct ktm_scx_mema_lease *lease,
                                      const struct ktm_scx_mema_request *request,
                                      u64 now_ns, u32 hardware_max)
{
    u64 duration;
    if (!lease || !request || !request->sequence || request->sequence<=lease->sequence ||
        request->khz>hardware_max || (request->khz ?
        (request->ttl_ms<10 || request->ttl_ms>250) : request->ttl_ms!=0)) return false;
    duration=(u64)request->ttl_ms*1000000;
    if (now_ns>~(u64)0-duration) return false;
    lease->sequence=request->sequence;
    lease->khz=request->khz;
    lease->floor_only=request->floor_only;
    lease->deadline_ns=request->khz?now_ns+duration:0;
    return true;
}
static inline u32 ktm_scx_mema_target(const struct ktm_scx_mema_lease *lease, u64 now_ns)
{
    return lease->khz && now_ns<lease->deadline_ns?lease->khz:0;
}
#endif
