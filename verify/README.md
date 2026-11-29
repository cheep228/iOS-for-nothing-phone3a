# Verify preinstalled apps

`ios165-root.img` ships two third-party apps. You can check that they are unmodified.

## Telegram 9.6.3 (`/Applications/Telegram.app`)
- `Telegram.app.sha256` — SHA-256 of every file in the bundle (731 files; `Slot_M_7.tgs` omitted, 7-Zip fails to read it from HFS+).
- Main binary `Telegram/Telegram`: `d0c17a38037bff5784c76b4375c1007a1e6c7238d2467aeba487e804385db769`
- Only the stock Telegram frameworks are present (MtProtoKit, Postbox, SwiftSignalKit, TelegramCore, TelegramUI + Swift runtime). No injected dylibs.
- Compare with any public decrypted Telegram 9.6.3 IPA: `Payload/Telegram.app` should have the same hashes.

How to check yourself:
```
7z x ios165-root.img "iOSRoot/Applications/Telegram.app" -oout
cd out/iOSRoot/Applications && sha256sum -c /path/to/Telegram.app.sha256
```

## Sileo 2.5.1
Not inside the image as an app: it is installed on first boot from the official package
`org.coolstar.sileo_2.5.1_iphoneos-arm.deb`:
`85f4d93ce78d2a84b776abf91adcbdac41746e751aa3506daaceddabfbf38599`
Compare with the .deb from https://github.com/Sileo/Sileo/releases (v2.5.1).
