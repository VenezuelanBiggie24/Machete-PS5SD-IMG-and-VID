Machete AI Studio 1.2.5 is a comprehensive stability and feature-completion release fixing broken backend endpoints, model catalog and preset issues, DualSense hardware triggers and touchpad input, TV dashboard layout and gallery handling, the Telegram Companion Bot, and Web Studio UI interactions.

## Fixes & Enhancements

- **Model Catalog, Presets & Downloader Reliability**:
  - Removed unsupported model architectures (`kokoro-82m`, `sana-1.6b`, `sana-0.6b`, `ltx-video-2b`, `sdxl-photomaker`) and cleaned stale presets.
  - Fixed `sdxl-lightning` size verification and `sd35-medium` CLIP encoder files (`clip_l.safetensors` and `clip_g.safetensors`).
  - Routed LoRA downloads (`wan21-fast`, `sdxl-lightning`) to the `loras/` directory with proper `# lora:` preset comments instead of nonexistent `--lora-model` flags.
  - Fixed downloader `fetch_whole()` file corruption on HTTP 200 OK responses and added live downloader path updates (`downloader_update_paths`) when switching storage devices.
  - Fixed model preset deletion across all detected model search directories.

- **DualSense Adaptive Triggers, Touchpad Cursor & TV Dashboard**:
  - Loaded `libScePad.sprx` via `sceKernelLoadStartModule` / `sceKernelDlsym` (bypassing weak stubs) and fixed `ScePadTriggerEffectParam` ABI layout (120 bytes) so L2/R2 adaptive trigger resistance and R2 shutter detent operate properly on console.
  - Added touchpad cursor support (`touch_active`, `touch_x`, `touch_y` mapped to 1920x1080 coordinates), radial deadzone on left stick, R2 rising-edge trigger generation, Options log toggle, Triangle favorite toggle preserving existing labels/titles, and first-press screensaver wake without firing accidental clicks.
  - Fixed TV dashboard overlapping elements, enabled video thumbnail rendering (`.thumbs/<name>.jpg`) and PNG `tEXt` prompt extraction, sorted initial gallery scan newest-first by modification time, and removed false Native HDR claims.

- **Telegram Companion Bot & Networking**:
  - Rewrote the Telegram Companion Bot with mutex-protected state, HTML escaping on all dynamic strings, UTF-8 safe caption truncation, case-insensitive command parsing with `@BotName` support, backlog skipping on startup, and `/start` auto-pairing when no chat ID is configured.
  - Moved generation onto an asynchronous worker thread so `/status` and `/cancel` respond immediately during active jobs.
  - Fixed `/turbo`, `/last`, `/gallery`, `/models`, `/switch`, `/size`, and proper `sendPhoto` / `sendVideo` / `sendAnimation` / `sendDocument` multipart uploads with explicit error reporting.
  - Hardened `HttpClient` (`EINTR` retry, duplicate header avoidance, 1xx interim response skipping, non-idempotent POST safety).

- **Web Studio UI, API Routes & System Stability**:
  - Exempted `/ps5sd/v1/app/icon` and `/ps5sd/v1/app/icon.png` from auth guards and matched stripped route paths in `sd_app_request` so the app logo displays cleanly.
  - Fixed `toggleTurboMode()` (`ReferenceError`, model family matching, clean LoRA toggle), auto-selected model `default_lora` entries, synced aspect-ratio buttons across loads/resets, and capped prompt permutations at 16.
  - Fixed Face Studio reference photo caching (`ref_images` for FLUX/Qwen, `init_image` for SDXL/SD), fixed Canvas Outpaint opaque margins and `window.outpaintCanvas` export, and added alpha preservation in `putBackOne()`.
  - Fixed double-JSON-stringification when sending gallery images/videos to Telegram, added `#help-fan` docs, masked Telegram token input (`type="password"`), fixed Director Camera natural phrasing, Style/Magic Polish deduplication, mobile Lightbox scoping, Light Mode contrast, and USB storage persistence across console reboots.

## Install

Install from the homebrew store (Machete AI Studio, PPSA99699), or unpack `PPSA99699.zip` into `/data/homebrew/` on the console and let ShadowMountPlus scan. Requirements: kstuff-lite, ShadowMountPlus, elfldr; ftpsrv on 2121 optional.

Credits: PS5SD by Darkatek7 (Heel Tobias), stable-diffusion.cpp (ggerganov / leejet), ps5-exporter (Marice), Machete Studio additions by VenezuelanBiggie24.

----

Machete AI Studio 1.2.5 es una actualizacion integral de estabilidad y correccion que repara rutas de backend, el catalogo y preajustes de modelos, los gatillos adaptativos y panel tactil del DualSense, la interfaz en TV y galeria, el bot complementario de Telegram y la interfaz web.

## Correcciones y Mejoras

- **Catalogo de Modelos, Preajustes y Descargas**:
  - Se eliminaron arquitecturas de modelos no soportadas (`kokoro-82m`, `sana-1.6b`, `sana-0.6b`, `ltx-video-2b`, `sdxl-photomaker`) y sus preajustes obsoletos.
  - Se corrigio el tamano de `sdxl-lightning` y los archivos CLIP de `sd35-medium` (`clip_l.safetensors` y `clip_g.safetensors`).
  - Se enrutaron los LoRAs (`wan21-fast`, `sdxl-lightning`) hacia la carpeta `loras/` usando `# lora:` en lugar de parametros `--lora-model` inexistentes.
  - Se corrigio la corrupcion de archivos en `fetch_whole()` al recibir HTTP 200 OK y se anadio actualizacion dinamica de rutas del gestor de descargas al cambiar de almacenamiento.

- **Gatillos Adaptativos DualSense, Puntero Tactil y Panel de TV**:
  - Carga nativa de `libScePad.sprx` con `sceKernelLoadStartModule` y `sceKernelDlsym` junto con la estructura exacta de 120 bytes de `ScePadTriggerEffectParam`, haciendo funcional la resistencia mecanica en L2/R2 y el efecto obturador en R2.
  - Soporte completo para cursor en el touchpad (coordenadas 1920x1080), zona muerta radial del stick izquierdo, disparo con R2, boton Options para alternar el registro en pantalla, Triangulo para marcar favoritos conservando titulo y etiquetas existentes, y despertar del protector de pantalla sin disparos accidentales.
  - Se corrigieron elementos superpuestos en la TV, se mostraron miniaturas de video (`.thumbs/<nombre>.jpg`), se leyeron prompts embebidos en PNG (`tEXt`) y se ordeno el escaneo inicial de la galeria del mas reciente al mas antiguo.

- **Bot Complementario de Telegram y Red**:
  - Reescritura segura con hilos, escape HTML en todos los textos dinamicos, truncado UTF-8 seguro, analisis de comandos insensible a mayusculas y con soporte `@BotName`, salto de mensajes antiguos al iniciar y emparejamiento automatico con `/start`.
  - Generacion asincrona en segundo plano para que `/status` y `/cancel` respondan al instante durante un trabajo activo.
  - Correccion de `/turbo`, `/last`, `/gallery`, `/models`, `/switch`, `/size` y subida multipart mediante `sendPhoto` / `sendVideo` / `sendAnimation` / `sendDocument`.

- **Interfaz Web Studio, Rutas API y Sistema**:
  - Correccion del logo (`/ps5sd/v1/app/icon`), error en `toggleTurboMode()`, seleccion automatica de LoRA por defecto, inyeccion de Face Studio (`ref_images` / `init_image`), Outpainting opaco y exportado, envio a Telegram desde galeria sin doble serializacion JSON, modo claro con alto contraste, persistencia de almacenamiento USB tras reiniciar la consola y correcciones de CSS en moviles.

## Instalacion

Instala desde la tienda homebrew (Machete AI Studio, PPSA99699), o descomprime `PPSA99699.zip` en `/data/homebrew/` en la consola y deja que ShadowMountPlus escanee. Requisitos: kstuff-lite, ShadowMountPlus, elfldr; ftpsrv en puerto 2121 opcional.

Creditos: PS5SD por Darkatek7 (Heel Tobias), stable-diffusion.cpp (ggerganov / leejet), ps5-exporter (Marice), mejoras de Machete Studio por VenezuelanBiggie24.
