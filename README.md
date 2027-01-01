# OnePlus Ace 6 (KTM) · uwuAOSP AK3 内核基线

对应 20270101-102711 签名包，内核 6.6.142-android15-8-4k-uwu。已核对 BakaSU 和 FinaSU 工作区中的原始 boot 与基线配置，两份分别一致。这里提供接入管理器之前的公共源码，方便自行选择实现。旧版 ReSukiSU 集成见提交 88c86f873。

## 目录与构建

- kernel/ 为内核主体，sm8750 是指向它的相对链接。请在 Linux 下克隆并保留符号链接。
- sm8750-modules/、sm8750-devicetrees/ 为配套模块和设备树，保持三个目录同级。
- configs/ktm-baseline.config 来自此次签名包对应的内核构建目录。没有预置管理器、发布私钥或手机镜像。

在配套 Android 源码环境中使用 Clang r596125 和内核构建工具。接入自选管理器时按对应项目文档处理 Kconfig、Makefile、配置及管理器证书。下面只演示内核构建，需先将工具链加入 PATH：

```sh
mkdir -p out
cp configs/ktm-baseline.config out/.config
make -C kernel O="$PWD/out" ARCH=arm64 LLVM=1 LLVM_IAS=1 CONFIG_OPLUS_DEVICE_DTBS=y CONFIG_KTM_DTB=y olddefconfig
make -C kernel O="$PWD/out" ARCH=arm64 LLVM=1 LLVM_IAS=1 CONFIG_OPLUS_DEVICE_DTBS=y CONFIG_KTM_DTB=y -j16 Image modules
```

打包 AnyKernel3 时使用 out/arch/arm64/boot/Image。自行核对目标 ROM 的模块符号、签名和内核版本。仓库未包含完整 ROM 工具链和 AK3 模板，尚未独立复编验证。

## 上游来源与致谢

**本仓库的内核源码及设备树来自 [nullcode1337](https://github.com/nullcode1337) 的仓库。**

感谢 nullcode1337 的源码维护与设备适配工作。本仓库基于其成果进行本地 ReSukiSU 集成、配置调整及构建整理，不将上游源码和设备适配工作归为本仓库维护者原创。

当前保存的内核及设备树是未包含 Git 元数据的本地源码快照，因此暂时无法准确标注原始仓库地址、分支及提交版本；确认后会补充。配套模块源码也随工作目录收录，其具体上游来源仍待核实。

其他主要上游项目：

- [Linux](https://www.kernel.org/)
- [Android Common Kernel](https://android.googlesource.com/kernel/common/)
- [ReSukiSU / BakaSU](https://github.com/Baka-SU/BakaSU)

各文件中已有的作者署名、版权声明和许可证均予以保留。

## 许可证与测试文件

保留各组件原有许可证、SPDX 标识和版权声明，各组件适用各自许可证。

SGX 自测目录中的 sign_key.pem 与本机 uwuAOSP、Avium 两份内核源码中的同名文件一致，随源码保留；本次尚未完成与公开上游版本的独立比对。
