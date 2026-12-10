# Need for Speed: Hot Pursuit Remastered — Android Native Port (`v2.1.0`)

[![Telegram](https://img.shields.io/badge/Telegram-@lshkports-26A5E4?style=for-the-badge&logo=telegram&logoColor=white)](https://t.me/lshkports)

[English](#english) | [Русский](#русский)

---

## English

A fork of [nx2android](https://github.com/shirai91/nx2android) (MIT License) with a custom Android launcher, adaptive touch HUD, and automatic GPU/CPU detection (Snapdragon Adreno / MediaTek Mali) for **Need for Speed: Hot Pursuit Remastered** (`010029B0118E8000`).

> [!IMPORTANT]
> **No game files or decryption keys are included.** You must dump `RomFS` from your own legally owned copy of the game. `prod.keys` does **not** need to be placed on your phone — it is only required once on PC when extracting `RomFS`.

### System Requirements
- **OS:** Android 12+ (`arm64-v8a` / 64-bit only; APK `minSdkVersion` is 29, native `libdmhost.so` is built against NDK API 31).
- **RAM:** 6 GB+ (8 GB+ recommended).
- **GPU:** Vulkan 1.1+ (Adreno 6xx/7xx/8xx or MediaTek Mali with PanVK / System Vulkan).
- **Verified Performance:** **60 FPS** at `720p` max settings on **Snapdragon 870 (Adreno 650)** with clean audio (no crackling).

### Installation (Prebuilt APK from Releases)
1. Download `NFSHPR_v2.1.0_full.apk` from **Releases** (`v2.1.0`) — or `NFSHPR_v2.1.0_patch.apk` if updating an existing installation.
2. Extract `RomFS` from your `.nsp` dump and copy it to your device at:
   `/sdcard/Games/NFSHPR/RomFS`
3. Install the APK, grant storage permission, and launch the game from the launcher.

### What's New in `v2.1.0`
- **Performance & Audio:** Major native CPU/GPU pipeline optimizations (`DM_VK_BDA=1`, `DM_VK_RP=1`, zero-copy buffers & UBOs, baked de-Maxwellized SPIR-V shaders). Audio crackling is resolved and `720p` max settings hit a stable **60 FPS** on Snapdragon 870.
- **Controls & UI:** Fixed touch/cop controls disappearing in events and corrected menu button prompts.
- **Compatibility & Diagnostics:** Added fix for Adreno 610/710 black-screen issues, **Extra Logs** diagnostic mode (with automatic prompt and log folder export on crash/black screen), extended FPS counter (with CPU/GPU frame time), in-launcher update checker, and Feedback links (GitHub + Telegram).

### Hardware Auto-Detection
- **Snapdragon (Adreno 6xx/7xx):** Turnip (`libvulkan_freedreno.so` / `libvulkan.purple.so`), `GMEM ON`.
- **MediaTek (Dimensity / Mali / Immortalis):** Bundled **PanVK 1.4.363** (`libvulkan_panfrost_jm.so` / `libvulkan_panfrost.so`) on Android 11+ with `/dev/mali0` and 4 KB pages, with automatic fallback to System Vulkan; includes `MESA_GRALLOC_LINEAR=1`, safe PanVK `vkCreateDevice` feature filtering, Dimensity driver-thread core offload, host query reset (`vkResetQueryPool`), deferred offscreen attachment clears, native R32F blend clamping, per-driver pipeline/prewarm caches, `MAILBOX`→`FIFO` swapchain fallback, and Mali fixes (`spv_no_clip`, `dualSrcBlend` fallback, `gralloc_extra`).
- **Adreno 8xx / Others:** System Vulkan / Purple.

### Repository Structure
- `nx2android/` — native host & Vulkan backend (HUD, FSR, shader baker, native render optimizations, Mali/PanVK & Turnip support)
- `launcher/` — Android launcher source code (`org.nx2a.nfshpr.launcher`)
- `LICENSE` — MIT License (`Copyright (c) 2026 seedds`)

### Credits & Acknowledgements
- **Original port author & engine:** [nx2android](https://github.com/shirai91/nx2android) (`seedds`)
- **MediaTek (Mali) renderer:** huge thanks to **lesad** ([https://github.com/lesad710](https://github.com/lesad710)) for implementing the MTK Vulkan renderer fixes.

### Status & Bug Reports
The port is actively developed with AI-assisted engineering. While `720p` max settings run at 60 FPS on Snapdragon 870 with clean audio, device-specific driver quirks can still occur on other SoCs.

When reporting bugs via GitHub Issues or Telegram, please include your **phone model / SoC** and attach the **log** (or use the built-in **Extra Logs** mode in the launcher).

### Community & Updates
- **Telegram:** [@lshkports](https://t.me/lshkports) — releases, devlogs, and test builds.

---

## Русский

Форк [nx2android](https://github.com/shirai91/nx2android) (MIT License) с кастомным Android-лаунчером, адаптивным сенсорным HUD и автоопределением GPU/CPU (Snapdragon Adreno / MediaTek Mali) для **Need for Speed: Hot Pursuit Remastered** (`010029B0118E8000`).

> [!IMPORTANT]
> **Игровые файлы и ключи в репозиторий не включены.** Для запуска требуется `RomFS` из вашей собственной легальной копии игры. `prod.keys` на телефон копировать не нужно — он нужен только один раз при извлечении `RomFS` на ПК.

### Системные требования
- **ОС:** Android 12+ (только `arm64-v8a` / 64-bit; в APK указан `minSdkVersion 29`, но нативный `libdmhost.so` собран под NDK API 31).
- **ОЗУ:** от 6 GB (рекомендуется 8 GB+).
- **GPU:** Vulkan 1.1+ (Adreno 6xx/7xx/8xx через Turnip / Purple / системный Vulkan; MediaTek Mali через встроенный PanVK 1.4.363 или системный Vulkan).
- **Проверено на практике:** на **Snapdragon 870 (Adreno 650)** в `720p` на максимальных настройках стабильные **60 FPS**, звук чистый без хрипов.

### Установка (готовый APK из Releases)
1. Скачайте `NFSHPR_v2.1.0_full.apk` из раздела **Releases** (`v2.1.0`) — или `NFSHPR_v2.1.0_patch.apk`, если обновляетесь поверх уже установленной версии.
2. Извлеките `RomFS` из вашего `.nsp` и поместите на устройство по пути:
   `/sdcard/Games/NFSHPR/RomFS`
3. Установите APK, выдайте доступ к хранилищу и запустите игру через лаунчер.

### Что нового в `v2.1.0`
- **Производительность и звук:** проведены масштабные нативные оптимизации CPU/GPU (`DM_VK_BDA=1`, `DM_VK_RP=1`, zero-copy буферы и UBO, запечённые де-максвеллизированные шейдеры). Звук больше не хрипит, на Snapdragon 870 в `720p` на максималках игра выдаёт **60 FPS**.
- **Управление и интерфейс:** исправлен слёт управления в гонках/за копов и отображение кнопок в меню.
- **Совместимость и диагностика:** добавлен фикс чёрного экрана для Adreno 610/710, режим **Extra Logs** (с подсказкой и быстрым переходом к логам при вылете/чёрном экране), расширенный счётчик FPS (с временем CPU/GPU), автопроверка обновлений в лаунчере и кнопка «Обратная связь» (GitHub + Telegram).

### Автоопределение железа
- **Snapdragon (Adreno 6xx/7xx):** Turnip (`libvulkan_freedreno.so` / `libvulkan.purple.so`), `GMEM ON`.
- **MediaTek (Dimensity / Mali / Immortalis):** Встроенный **PanVK 1.4.363** (`libvulkan_panfrost_jm.so` / `libvulkan_panfrost.so`) на Android 11+ с `/dev/mali0` и страницами 4 КБ (с автофоллбэком на системный Vulkan); включены `MESA_GRALLOC_LINEAR=1`, безопасная фильтрация фич `vkCreateDevice` под PanVK, вынос потоков драйвера с prime-ядра на Dimensity, хост-сброс запросов (`vkResetQueryPool`), отложенная очистка буферов, нативные R32F-буферы без некорректного блендинга, раздельные кэши конвейеров/прогрева по драйверу, фоллбэк `MAILBOX`→`FIFO` и Mali-фиксы (`spv_no_clip`, фоллбэк `dualSrcBlend`, `gralloc_extra`).
- **Adreno 8xx / прочие:** Системный Vulkan / Purple.

### Структура
- `nx2android/` — нативный хост и Vulkan-бэкенд (HUD, FSR, бейкер шейдеров, нативные оптимизации и поддержка Mali/PanVK и Turnip)
- `launcher/` — исходники Android-лаунчера (`org.nx2a.nfshpr.launcher`)
- `LICENSE` — MIT License (`Copyright (c) 2026 seedds`)

### Авторы и благодарности
- **Базовый проект и движок порта:** [nx2android](https://github.com/shirai91/nx2android) (`seedds`)
- **Рендер под MediaTek (Mali):** огромная благодарность **lesad** ([https://github.com/lesad710](https://github.com/lesad710)) за доработку Vulkan-рендера под MTK.

### Баг-репорты и обратная связь
При баг-репортах в GitHub Issues или Telegram указывайте **модель телефона / процессор** и прикладывайте **лог** (можно снять через встроенный режим **Extra Logs** в лаунчере).

### Telegram-канал
- **Новости, обновления и тестовые сборки:** [@lshkports](https://t.me/lshkports)
