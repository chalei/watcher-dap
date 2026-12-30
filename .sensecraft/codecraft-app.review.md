# CodeCraft Hub App Review — Watcher DAP

- **Workspace**: `/Users/macbook/watcher-dap-workspace/watcher-dap` (not a git repo)
- **Auth**: Global (`org_id: 424854701555712`, `key_id: C1908H1K8QZ71QQI`)
- **User Decisions**:
  - BOM SKU: `113991315` (`SenseCAP Watcher Clear Enclosure`, verified via `sensecraft-cli app bom search --name "SenseCAP Watcher"`)
  - Scene: `"4"` (`Art & Interaction` — closest valid ID from `model constants` to user's "Entertainment" preference)
  - Permissions: `allow_commerce=1`, `allow_remix=0`, `source_repo_url=null`
  - Activity: `activity_id=2` (`AI 造物大赛`, window `2026-12-17T16:00:00Z` to `2027-01-25T15:59:59Z`, verified via `sensecraft-cli app activity list`)
  - Cover Image: Generated 1200x900 (4:3) PNG via local SVG rasterization (`rsvg-convert`)
- **Artifacts**:
  - `.sensecraft/watcher-dap-merged.bin` — 1,858,304 bytes, SHA-256 `0ca21f5a7a5bca3527ebd416b27892b6fb9e58629284d7ffb815780a6f3bac77`, uploaded as `https://sensecraft-statics.seeed.cc/refer/firmware/424854701555712/1798599435825_NYNYES_watcher-dap-merged.bin` (`device_id=113991315`, `flash_address=0x0`, `muse_gadget=false`, `full_flash=false`)
  - `.sensecraft/cover.png` — 190,590 bytes, SHA-256 `36f964cc62304272eb1a00242662c810b48e570ede37e1cf342be8230272cbac`, uploaded as `https://sensecraft-statics.seeed.cc/refer/pic/1798599487392_EMoOB6_cover.png`
- **Security / Credential Check**: No access keys, device keys, or SDK tokens embedded in firmware or manifest (Wi-Fi SoftAP uses local device hotspot `Watcher-DAP` / `watcherdap`).
