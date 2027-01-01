# KTM OEM Wi-Fi backend source port

Source: OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8750
Branch: oneplus/sm8750_b_16.0.0_ace_6
Original copyright and licensing retained in each source file.

These two external modules are built for vendor_dlkm. They are intentionally not
listed in boot/recovery/vendor modules.load. No init script loads them and no
userspace owner enables SLA yet. Do not interpret packaging as completed Wi-Fi
enhancement or load them merely because compilation succeeded.

KTM adaptations: unconditional external-module Kbuild, CAP_NET_ADMIN control,
validated minimum attribute lengths and kernel-sourced netlink port IDs,
module registration unwind, family module ownership, bounded RouterBoost packet
count and packet/destination checks. SLA interface names require an in-payload
NUL before logging/copying.

The original message and family numbers remain unchanged. GPIO-type WSA is not
ported here: it requires separately verified board pinctrl and is distinct from
STBC/MRC. Current Android routing integration and full policy owners are pending.

Compile/module-import CRC/load/disable/unload tests are required. No core kernel
structure fields or baseline configuration are changed by this source addition.
