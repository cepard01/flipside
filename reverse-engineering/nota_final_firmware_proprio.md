# Dossiê — Criar firmware próprio (M-VAVE / Donner Pocket AMP, JieLi AC791N)

**Projeto:** `flipside`  
**Base de análise:** engenharia reversa (somente leitura) de  
- **Pendel** (hugelton/Pendel, v1.1.0, GPL-3.0-only + pendel-bsp MPL-2.0) — `_repos/Pendel`  
- **Pocket Onyx** (28spawn/Onyx, v1.19, GPL-3.0-only) — `/home/cepos/Desktop/pocketonyx/custom-fw`  

Relatórios detalhados: `notes/01-pendel-platform.md`, `notes/02-pendel-dsp.md`, `notes/03-onyx-platform.md`, `notes/04-onyx-dsp.md`.

---

## 1. O que temos em mãos (fato)

| Item | Pendel | Onyx (Pocket Onyx) |
|------|--------|--------------------|
| Alvo | M-VAVE Pocket AMP | M-VAVE/Donner (mesmo SoC AC791N / WL82) |
| SoC/CPU | JieLi AC79 (WL82), pi32v2 32-bit | JieLi AC791N / WL82, pi32v2 (q32DSP) |
| Toolchain | JieLi clang `-target pi32v2 -mcpu=r3` | igual (`PI32_CC`, `pi32v2-ld`, objcopy) |
| Flash | 1 MiB SPI NOR (JEDEC `0x856014`, P25Q80) | 1 MiB (mesma política SFC/chave `0x980F`) |
| RAM | ~72 KiB app + POOL ~368 KiB | ~96 KiB app + POOL 147.456 B |
| Áudio | 44118 Hz, 32 frames/bloco (~725 µs) | 44.1 kHz, 64 amostras/bloco (~1.451 ms) |
| Cadeia | IN → EFX1 → EFX2 → EFX3 → AMP → TAPE | 8 slots reordenáveis (DYN→DRIVE→AMP→CAB→EQ→MOD→DLY→REV) |
| UI | 240×240 ST7789 (init **não verificado em hardware**) | 240×240 (ST7789 vs ST7735S — **discrepância**) |
| Controles | 6 botões (PH6/PH8/PH9/PA0/PA1/PA3) + encoder PC0/PC1 | 6 botões + encoder (mesma placa) |
| USB | Device FS: app `1209:000A`, loader `1209:000B`, MIDI+CDC+UAC | `1209:0001`, MIDI EP1, CDC EP2/3, UAC EP4 |
| BLE | nunca habilitado | BLE-MIDI 1.0 (stack Optimist) |
| Boot | m-bootloader 1.2, guarda 2 boots, stall 3 s, self-rescue 5 s | CRT0 entry.S, self-rescue 5 s, guarda de boot |
| Instalação | `.fwsc` + `pa_install.py` / web installer (Web MIDI SysEx) | `.ufw/.fwsc` + `pa_install.py` / editor web |
| Download mode | UBOOT `4C4A:8057` via jl-uboot-tool / softkey SysEx | `USB_KEY 0x16EF` → `4C4A:8057`, dongle RP2040 |

**Conclusão chave:** os dois projetos são firmwares alternativos para a **mesma placa**. Um firmware próprio herda naturalmente:
- o **BSP de hardware** (MPL-2.0, `pendel-bsp`: clocks, flash, GPIO, LCD, áudio ALNK, USB device, entry.S) — reutilizável com pouca adaptação;
- o **pipeline de empacotamento e instalação** (`.fwsc`, SFC/XOR `0x980F`, loader OTA em `0xB8000`, `pa_install.py`, web installer);
- o **modelo de áudio** (blocos, Q21, cadeia de efeitos);
- o **caminho de recuperação** (mask-ROM UBOOT, jl-uboot-tool, dongle RP2040).

---

## 2. Stack legal — o que pode e não pode reutilizar

| Componente | Licença | Pode copiar para firmware próprio? | Condição |
|------------|---------|------------------------------------|----------|
| pendel-bsp (hardware layer: clocks, flash, GPIO, LCD, áudio, entry.S) | MPL-2.0 | **Sim** | manter avisos de licença, marcar mudanças `PA-MOD` (como o Onyx faz) |
| App Pendel (efx, looper, tuner, UI, main) | GPL-3.0-only | **Sim, mas obriga GPL-3.0** para todo o binário derivado | se quiser firmware proprietário/fechado, **não copie**; reimplemente do zero |
| App Onyx (DSP, NAM, FX, 8 slots, presets) | GPL-3.0-only | idem | idem |
| SDK JieLi 3 arquivos (`uboot.boot`, `cfg_tool.bin`, `eq_cfg_hw.bin`) | Apache-2.0 | Sim (para montar imagem `.fwsc`) | baixar de `pkgman.jieliapp.com` / Gitee, não redistribuir cegamente |
| RF start-up table (vendor) | Apache-2.0 | Sim | só essa tabela é vendor-derived permitida no Onyx |
| Stack BLE Optimist | GPL-3.0-only OR MPL-2.0 | Sim | mesma condição do BSP |
| NAM (Steven Atkinson) WaveNet | MIT (NAM) | Sim | arquitetura A2/A2-Lite |
| Firmware oficial M-VAVE | proprietário | **Não** | não redistribuir; só reconhecido por SHA-256 para volta ao stock |

**Recomendação para firmware próprio (fechado ou com licença própria):** reutilize o **pendel-bsp (MPL-2.0)** e reimplemente o **app/DSP/UI do zero** (ou adapte fragmentos pequenos, não copiar blocos GPL). Se não se importar com GPL-3.0, pode derivar diretamente do Pendel ou Onyx.

---

## 3. Plataforma consolidada (números para usar no seu firmware)

### 3.1 Memória e boot
- App executado in-place (XIP) a partir de `0x02000120` (flash `0x4000`).
- CRT0 (`entry.S`/`fm1_cstart`): configura stacks, zera `.bss`, copia `.ram_text`/`.ramfn`/`.data` para SRAM, chama `pa_main_loop`.
- SRAM app a partir de `0x01C00000`; POOL grande arena zerada no boot.
- Watchdog via P33 (`FM1_P3_WDT_CON=0x80`, clear key `0x5A`); guarda de boot com magic `"PND1"` (Pendel) / `0x52455343` (Onyx); stall de 3 s; 2 boots falhos → UBOOT.

### 3.2 Flash de 1 MiB (layout Pocket AMP)
```
[0x000000,0x004000)  cabeça JLFS + SPL (0xA0) + isd_config.ini
[0x004000,0x0A5000)  app (cifrado SFC, chave 0x980F)
[0x0A5000,0x0BD000)  VM + staging OTA [0xB8000,0x0BD000)
0x0BCF00             registro de atualização (OTA_RES)
0x0BD000             BTIF
0x0BE000             OTP
[0x0BF000,0x0FF000)  USR (40000 B)
0x0FF000             key_mac
```
- Loader só escreve `[0x4000,0xA5000)` (app) ou `[0xA5000,0xBD000)` (registros VM). Nunca cabeça/BTIF/OTP/USR.
- App área máxima: Pendel `0xA0000`; Onyx `0x81CD9` (~531 KiB) — ambos cabem antes de `0xA5000`.

### 3.3 Pacote `.fwsc` / `.ufw`
- Header flash fixo 32 B; entradas JLFS de 32 B (`<HIIBBH16s`); CRC16 polinômio `0x1021` init 0.
- SFC/XOR: cada bloco de 32 B com stream cipher (poly `0x1021`), chave `key ^ ((offset-base)>>2)`; `0xFFFF` para cabeças.
- Chip key `0x980F` derivada de `isd_config.ini` via `chipkey_decode()`; pacote de outro chip rejeitado antes de qualquer erase.
- Identidade: `"Pocket AMP_9XY"` (Pendel) / `"Pocket AMP_105"` (Onyx); loader `ota-<modelo>`; marcador `PENDEL-LOADER-01` / `ONYX-LOADER-0001`.
- USB VID:PID: Pendel `1209:000A` (app), `1209:000B` (loader); Onyx `1209:0001`. UBOOT `4C4A:8057`, stock `3654:7756`.

### 3.4 Protocolo SysEx (reutilizável no seu instalador)
- Frame: `00 59 | cmd | len24le | payload | ~sum` ; max payload 256 B.
- Comandos Onyx 1..84 + famílias `80..84` (custom), canal `7D` (diagnóstico flash/RAM/BLE), OTA `F0 22 24 35`.
- Pendel: SysEx para entrar no UBOOT (soft key); `pa_install.py` valida pacote por SHA-256 ou marcador.

### 3.5 Recuperação (anti-brick)
- `jl-uboot-tool` (kagaimiq) entra no download mode da mask ROM; `pa_dev.py uboot` dispara por SysEx.
- Backup de 1 MB duas vezes e comparação (pré-requisito antes de qualquer flash).
- Dongle XIAO RP2040 (Transporter) força download via D+/D− se o bootcode estiver corrompido.
- `jl_safe_flash.py` (IDENTITY/PROTECTED/ledger/journal/dry-run) — modelo de flashing seguro para reimplementar.

---

## 4. DSP consolidado (se o seu firmware fizer áudio)

| Parâmetro | Pendel | Onyx |
|-----------|--------|------|
| Taxa | 44118 Hz | 44.1 kHz |
| Bloco | 32 frames (~725 µs) | 64 amostras (~1.451 ms) |
| Aritmética | int16 / Q8 / Q16 (efectos), ±65535 master | Q21 principal (`PA_Q21_ONE = 1<<21`) |
| Orçamento CPU | ~725 µs/bloco | 522.448 ciclos/bloco = 8.163 ciclos/amostra (@360 MHz suposto; datasheet 320 MHz) |
| Efeitos | drive, fuzz, filter, auto-wah, crush, phaser, flanger, tremolo, wobble, pitch, delay, room, noise, gain | DYN 5, DRIVE 6, EQ 3, MOD 7, DLY 9, REV 7 |
| AMP | clean/crunch/lead + tone stack | 20 amps de fábrica + tone stack 4 bandas |
| TAPE | 9 s looper 4-bit ADPCM (VOL+/VOL-) | — |
| NAM | — | A2-Lite (23 camadas, 1871 pesos, ~84 KB), 15 slots de 8 KB |
| CAB | — | FFT particionada, 1024 taps, 16 partições, Q18 |
| Drums | metrônomo 1–8 batidas | Groove Station 13 vozes @22.05 kHz, 40 grooves |
| Tuner | autocorr/YIN, E1–E6 | YIN decimado /4, janela 512, 58–1002 Hz, histerese 62 cents |

**Reutilizável do Onyx (não-GPL se reimplementado):** `fixedpoint.h` (q21_mul, saturação, TPDF dither), `pa_oversample.h` (HIIR 2 estágios), `fft_conv.c` (C puro), `hw_accel.c` (acelerador `0x01EE0400` com fallback CPU), `tuner.c`, `drums_synth.c`.

---

## 5. Plano de implementação — firmware próprio (6 fases)

### Fase 0 — Toolchain e hello world no chip (sem riscos de brick)
1. Instalar o toolchain JieLi: `pkgman.jieliapp.com/s/linux-toolchain` (Linux) + post-build. Endereço esperado: `/opt/jieli/...` com `bin/clang -target pi32v2`, `pi32v2-ld`, objcopy.
2. Baixar os 3 arquivos SDK Apache-2.0 (`get_sdk_files.py` do Onyx mostra as URLs Gitee fixas + SHA-256).
3. Clonar `pendel-bsp` (MPL-2.0) e copiar `boards/pocketamp/` como base de hardware.
4. Compilar um **app mínimo** que só acende o backlight/piscar LED e responde no CDC-ACM ou USB MIDI. Gravar **apenas via jl-uboot-tool em download mode** (não pelo loader do app ainda).

### Fase 1 — BSP mínimo + app vazio (boot seguro)
- Porta `board_pocket_amp.h` (pinos LCD ST7789, botões, encoder, ADC).
- `app.ld` com regiões XIP/RAMTEXT/RAM/POOL/NOINIT igual ao Pendel/Onyx.
- Guarda de boot (magic próprio, ex.: `"FLIP1"`), watchdog, stall detector, self-rescue para UBOOT.
- Código de flash (SFC/XOR `0x980F`) e leitura JEDEC `0x9F`.
- **Não escrever na flash do app ainda** — validar por UBOOT/dump de RAM.

### Fase 2 — Áudio (ISR ALNK0 + bloco)
- ALNK0 I2S: PA4 MCLK, PA5 SCLK, PA6 LRCK, PA7 DAT0, PA8 DAT1; meias-metades de 64 frames.
- ISR IRQ 11; processar bloco; saída mono duplicada; volume do potenciômetro PA10 (SARADC ch2, histerese 2%).
- Taxa: decidir 44118 Hz (Pendel) ou 44.1 kHz (Onyx). A diferença nominal é ~400 ppm — não crítico para começar.

### Fase 3 — Motor DSP (reimplementar, não copiar GPL)
- Grafo de blocos: entrada → DC blocker → efeitos → amplificador → saída → master → DC blocker → dither.
- Filtros biquad Q21, LUTs sigmoid/tanh, oversampling HIIR para drives.
- Cadeia mínima: 3 efeitos (Pendel) ou 8 slots (Onyx) — comece com 3.
- Looper 4-bit ADPCM (opcional, diferencial do Pendel).
- Orçamento: almejar ≤ 8.163 ciclos/amostra; medir com `audio_us` via console (Pendel expõe).

### Fase 4 — UI (240×240 ST7789)
- Framebuffer RGB565 via SPI1 (CS PB1, DC PB5, BL PA9 ativo-baixo).
- `MADCTL=0x60`, linhas RASET 40..279. **Atenção:** init do LCD marcado `UNVERIFIED` no Pendel — confirmar em hardware antes de afirmar.
- Fontes 5×7, ícones, keycaps (ferramentas `gen_aa_font.py`, `gen_ui_palettes.py`, `gen_icons.py` do Pendel são portáveis).
- Máquina de estados: HOME, preset, edição de parâmetros, salvar, metrônomo, afinador.

### Fase 5 — Empacotamento e instalador
- `pa_pkg_make.py` (gera `.fwsc` com cabeça JLFS, SFC, app cifrado).
- `pa_install.py` + web installer (`paota.js`, `index.html`, Web MIDI SysEx) — adaptar identidade do seu produto.
- Fast install: comparação de CRC16+CRC32 por setor, pular setores iguais, retomada se a energia cair.

### Fase 6 — Recovery e distribuição
- Documentar backup obrigatório de 1 MB antes do primeiro flash.
- Manter caminho de volta ao firmware oficial (reconhecido apenas por SHA-256).
- Releases com `SHA256SUMS`, `LICENSE`, `LICENSING.md`.

---

## 6. Riscos e mitigações (obrigatório ler antes de gravar)

| Risco | Fonte | Mitigação |
|-------|-------|-----------|
| **Brick** (flash corrompido, unidade não inicia) | qualquer escrita na flash | Backup de 1 MB (2×, comparado) ANTES de gravar. Ter `jl-uboot-tool` + dongle RP2040 pronto. Nunca confiar em "só um setor". |
| **LCD init não verificado** | Pendel `pa_lcd_init.h` UNVERIFIED; ST7789 vs ST7735S discrepância no Onyx | Testar o init em hardware real cedo; ter uma build "só display" para ajustar MADCTL/gamma. |
| **Relógio CPU incerto** | 360 MHz suposto vs datasheet 320 MHz; % de carga ~11% otimistas | Não dimensionar DSP no limite; medir `loops_per_ms` no boot (Pendel faz isso) e calibrar. |
| **Bug de multiplicação 64-bit pi32v2** | `docs/CPU.md`: `int64_t` entre loads de 16 bits pode corromper bit a 360 MHz | Evitar `int64_t` em caminhos críticos do firmware; usar Q21/Q31 de 32 bits; testar sob `-O2` do toolchain JieLi. |
| **Encoder comportamento variável** | Pendel: anti-horário pode não usar quadratura por unidade/lote | Log de encoder no console; suporte a ambos os modos; calibração por unidade. |
| **Bateria limiares provisórios** | 550/581/612 (Pendel) são PROVISÓRIOS | Calibrar em unidade descarregando; não desligar por bateria baseado nisso no início. |
| **Segundo núcleo (SMP) não validado** | Onyx `PA_FEAT_SMP_CPU1=0` desligado; comportamento cache/barramento não testado | Começar com CPU1 desligado; só ligar após medição em hardware. |
| **NAM cabe em ~84 KB RAM** | Onyx A2-Lite; A2-Full não cabe na POOL | Se usar NAM, planejar A2-Lite e alocação estática na POOL. |
| **Toolchain não disponível localmente** | `clang` do sistema não tem target `pi32v2` | Baixar toolchain JieLi (Linux/Docker) — sem ele, não há build para o chip. Apenas host/WASM é possível com clang genérico. |

---

## 7. Próximos passos imediatos (ordem sugerida)

1. **Baixar toolchain JieLi** de `pkgman.jieliapp.com/s/linux-toolchain` (confirmar se precisa de cadastro).
2. **Fazer backup de 1 MB do seu Pocket AMP** (se já tem uma unidade com firmware) via `jl-uboot-tool` antes de qualquer coisa.
3. **Copiar `firmware/bsp/boards/pocketamp/`** do Pendel como base do seu BSP e criar um app vazio que só pisca backlight/responde USB.
4. **Decidir licença:** GPL-3.0-only (derivar do Pendel/Onyx) vs MPL-2.0 + app próprio (fechado ou licença aberta à sua escolha).
5. **Criar o repositório** em `/home/cepos/Projects/flipside/firmware` com as pastas `bsp/`, `app/`, `tools/`, `web/`.

Todos os números acima vêm de leitura estática dos fontes (`path:line` nos 4 relatórios de notas). Nenhum comando de gravação em hardware foi executado nesta sessão.
