/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef KTM_GPU_FLOOR_STATE_H
#define KTM_GPU_FLOOR_STATE_H
#ifdef __KERNEL__
#include <linux/types.h>
typedef u64 ktm_gf_u64;
typedef u32 ktm_gf_u32;
#else
#include <stdint.h>
typedef uint64_t ktm_gf_u64;
typedef uint32_t ktm_gf_u32;
#endif
struct ktm_gpu_floor_state {
    ktm_gf_u64 token,expires_ms;
    ktm_gf_u32 hz;
};
static inline ktm_gf_u32 ktm_gpu_floor_get(const struct ktm_gpu_floor_state *s,ktm_gf_u64 now) {
    return s && s->token && now<s->expires_ms ? s->hz : 0;
}
static inline int ktm_gpu_floor_update(struct ktm_gpu_floor_state *s,ktm_gf_u64 token,
        ktm_gf_u64 now,ktm_gf_u32 hz,ktm_gf_u32 ttl,ktm_gf_u32 maximum) {
    if(!s || !token || !hz || !maximum || hz>maximum || ttl<1 || ttl>1500 ||
            now>(ktm_gf_u64)-1-ttl)return -1;
    if(ktm_gpu_floor_get(s,now) && s->token!=token)return -2;
    s->token=token;s->expires_ms=now+ttl;s->hz=hz;return 0;
}
static inline int ktm_gpu_floor_release(struct ktm_gpu_floor_state *s,ktm_gf_u64 token) {
    if(!s || !token || (s->token && s->token!=token))return -1;
    s->token=0;s->expires_ms=0;s->hz=0;return 0;
}
#endif
