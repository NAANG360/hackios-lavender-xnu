# wifi

- **Hardware:** Qualcomm WCN3990 (`compatible = "qca,wcn3990"` on SDM660 SNOC), paired with the SDM660 MSS/QDSP6 modem (`MODEM.MDT`) and Bluetooth on SLIMbus (`btfmslim_codec`).
- **Code (active):**
  - `lavender_modem.c` — SDM660 MSS/QDSP6 PIL loader and TrustZone authentication (`sweetmodem=3`).
  - `lavender_wlan.c` — WCN3990 power rails, SMEM/SMP2P, RPM-SMD v0, GLINK/QRTR, RAM-cached TFTP server (`WLANMDSP.MBN`), WLFW QMI handshake, SNOC CE/WMI/HTT radio stack, and `en0` + `Apple80211` station bridge (`sweetwlan=4`).
  - `bsd/dev/lavender_net.c`, `bsd/dev/lavender_sta.c`, `bsd/dev/lavender_apple80211.c`, `iokit/Kernel/arm/LavenderWLAN.cpp` (in patch `0725`) — BSD `en0` interface, `IO80211Controller` + `IO80211InterfaceRole = "Infrastructure"` IOKit publication, and `SIOCGA80211`/`SIOCSA80211` ioctl bridge.
- **Patches:** `0700`, `0722`–`0726`, `0728` (RAM-cached TFTP to prevent 15 s modem `elf_loader` SSR timeout), `0729` (early `en0` + `IO80211Controller` attach before `wifid` starts so Settings → Wi-Fi is not greyed out and Control Center toggles work).
- **Boot-args:** `sweetwlan=4 sweetwlandelay=6 sweetmodem=3 sweetmodemdelay=20` (now default in `.github/workflows/xnu.yml`).
- **Remaining:** Verify end-to-end AP scan, WPA2-PSK join, DHCP, and long-session stability without modem SSR.

Reference mirror: `TopazModem.cpp` (topaz WLAN/modem reference).
