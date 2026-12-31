# Qualified entry memory serial fixtures

Archived from the isolated native runner on 2026-09-21; mips and mips64 were
re-archived on 2026-12-15 (host QEMU 8.2), after Malta PROM discovery made
their maps qualifiable, and x86_64 on 2026-12-31, after its image moved to
high addresses. These fixtures exercise its acceptance parser only;
replaying text does not prove a fresh native run. The loongarch64 and legacy
arm32 samples have no qualified map and perform no page writes.
Complete per-run receipts, ELF images and sources are retained separately.

```json
[
  {
    "architecture": "i386",
    "sha256": "6691a485aa07f15b3e73245a46ea8628cdb6f8b49e8b172d71a6f6112c056337",
    "result_sha256": "bfde325b761eca7111a2de65151c6175d097ffa20808c8d21b736767f2bfea7c"
  },
  {
    "architecture": "x86_64",
    "sha256": "8f9dfe8d92e36c6bf0b593b9c8c529c259240c0b2ab4083e45504a099fac53bf",
    "result_sha256": "47c75924f88abd056342c651521ad50fd29a070d859b617f4a4ee7105baaee33"
  },
  {
    "architecture": "aarch64",
    "sha256": "304140f36e2711cfcbcd8910d819595b64c332bd8e3be96516205e98350c4d46",
    "result_sha256": "04c0394fc566474669ee5aeed3b7755c164aad376a88fb171fa90e07a9986854"
  },
  {
    "architecture": "arm32",
    "sha256": "ef8abe31291395d84bc50100a95d38567cbfe38e12cef116f349d77aa41d999a",
    "result_sha256": "4acba5f908f0072c9249ac3019f2e1f82a96dc60d912494a14dcb2adc6421e26"
  },
  {
    "architecture": "rv64",
    "sha256": "faaf9f94686fb20c4c83b63718621a75108d17e9d6ec8dbc3964dddc6faa9b1e",
    "result_sha256": "33660fad21cfc3b48fd558d03e7d55d286bab43920e1db0612a78daa392a1c45"
  },
  {
    "architecture": "rv32",
    "sha256": "a15583b789faf62a35680659dab9ddfb1d93f6dc2ce8592b0d8f04bd5e503fac",
    "result_sha256": "3f1646514e8379576f029c95140bf0d4dcbdb2f298acc14c65432d371f6b20ff"
  },
  {
    "architecture": "loongarch64",
    "sha256": "4e36c37d76296496526749a337aa5dbb4c2eca0ba568bb9d506a1c2dd40db812",
    "result_sha256": "ef416143220872d54dabe8e3c0d783c76610fae687da16746858d187ce37acca"
  },
  {
    "architecture": "mips",
    "sha256": "d971d7cd4a7ab6de45e03403b53135994b0e386264be4707b8f6d0aaf1dc9d91",
    "result_sha256": "5a1e1be784082c3d34d5031d18045e9cb8b51aa4d1d0bc7ac4e323a01abad447"
  },
  {
    "architecture": "mips64",
    "sha256": "820f282d03d4005f057eede75c6e453b3395507ce397e63f7cd6f4120b8b9140",
    "result_sha256": "ffe123ac27d0f1b253fa1a192e3378115d6b5825ff80979dcb14afb734f64fe2"
  },
  {
    "architecture": "ppc",
    "sha256": "c248b1dbef5d9ba60f01173e5530d7cb0ad50ef55cebd9a84f590f72d87a972a",
    "result_sha256": "1c777c51d4dc820d52a55bb934da2faf4cd58e2075077301026c57cb8181355a"
  }
]
```
