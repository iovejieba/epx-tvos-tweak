# EplayerXTV tvOS — os_crash bypass dylib

## 问题
自签后启动即崩：
```
PFCloudKitContainerProvider containerWithIdentifier:options:
  -> os_crash()   (EXC_BREAKPOINT / SIGTRAP)
```
原因：`NSPersistentCloudKitContainer` 在 load store 时强制连接 CloudKit，
但自签 entitlement 不含 `com.apple.developer.icloud-*`，CoreData 主动 abort。

## 方案
注入 dylib，两层防护：
1. **替换 os_crash 的 GOT 槽** → 进程不再被 abort
2. **swizzle `-[PFCloudKitContainerProvider containerWithIdentifier:options:]` → 返回 nil**
   → CoreData 降级为本地存储，根本不发起 CloudKit 连接

## 编译
GitHub Actions 自动构建（`.github/workflows/build-tvos-tweak.yml`），
产物在 Actions → Artifacts → `osCrashBypass-tvos`。

## 注入
```bash
python TVOS/tweak/inject_dylib.py \
  --ipa EplayerXTV_1.1.7_dumped.ipa \
  --dylib osCrashBypass.dylib \
  --out EplayerXTV_bypass.ipa
```
然后正常签名安装。

## 备注
- dylib 用 `-Wl,-undefined,dynamic_lookup`，不依赖 CoreData 链接
- 头部预留空间已验证：可用 3624 字节，LC_LOAD_DYLIB 只需 56
