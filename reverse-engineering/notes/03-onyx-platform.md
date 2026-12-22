# Onyx — Plataforma, flash, protocolos e ferramentas

Relatório de engenharia reversa (somente leitura) do firmware open-source **Onyx** para o
pedal M-VAVE **Pocket Onyx** (SoC JieLi AC791N / WL82, pi32v2). Repo analisado:
`/home/cepos/Desktop/pocketonyx` (nenhum arquivo do repo foi modificado). Escopo: hardware,
boot, flash, formatos, protocolos USB/SysEx/BLE, recuperação, emulador/WASM, build e
compatibilidade com o firmware de fábrica — **algoritmos de DSP não são cobertos**.

Legenda: **[F]** fato documentado no código/ferramenta; **[I]** inferência derivada de
evidências parciais; **[D]** discrepância ou ambiguidade detectada. Citações usam caminhos
relativos à raiz do repo e linhas no formato `caminho:linha`.

## 1. Hardware e mapa de memória

- **SoC/CPU**: JieLi AC791N / WL82, núcleo `pi32v2` (q32DSP). Toolchain: clang `-target
  pi32v2 -mcpu=r3`, linker `pi32v2-ld`, objcopy `pi32v2` (`custom-fw/Makefile:24-40`).
  XIP flash base `0x02000000`, SRAM a partir de `0x01C00000` (`custom-fw/include/pa_hw.h:5`).
- **Clock da CPU**: `PA_CPU_HZ = 360000000u` é **suposição**, não medição; o datasheet do
  AC791N indica 320 MHz e a conversão usa Timer4 a 24 MHz ×15 (`custom-fw/include/pa_config.h:13-21`,
  `custom-fw/src/board/main.c:454`). O Timer4 (`0x00010800`, contador em `+0x04`) é um timer
  de 24 MHz usado como relógio de ciclos; o relógio de ms (`plat_ms`) incrementa via
  `pa_ms_clock_tick(&g_ms_clock, JL_TIMER4_CNT, 24000u)` e dá volta a cada 2^32 ms ≈ 49 dias
  (`custom-fw/src/board/main.c:421-447`). O comentário reitera que Timer4 **não** é o
  watchdog (`custom-fw/include/pa_hw.h:120-132`), com `_Static_assert` impedindo a colisão
  (`custom-fw/include/pa_hw.h:155-156`).
- **Áudio**: 44,1 kHz nativo, blocos de 64 amostras (`custom-fw/include/pa_config.h:11-12,22`);
  interface ALNK0 full-duplex I2S em `0x00012E00` (`custom-fw/include/pa_hw.h:37-48`); controle
  do motor de áudio em `0x00020000` bit 8 (`custom-fw/include/pa_hw.h:96-98`). A DMA/ISR do
  ALNK0 é o IRQ 11 (`custom-fw/src/board/entry.S`/`audio_alnk.c:299`).
- **Acelerador DSP**: bloco de registradores `0x01EE0400` (status/cmd: bit7 ready, bit6 ack,
  escrever `0x149` = START), bloco de comando em `0x01C1046C` e flag de busy em `0x01C0BFEC`;
  palavras de operação: FIR/IR `0x15009010` e MATMAC/GRU `0x1500A010` (`custom-fw/include/pa_hw.h:19-35`).
- **Periféricos mapeados** (`custom-fw/include/pa_hw.h`): SPI1 (display) `0x00011D00`
  (`:50-56`); Timer2 `0x00010600` (`:58-59`); GPIO A/B/C/H em `0x50000/0x50040/0x50080/0x501C0`
  (`:61-92`); P33 companion MCU por mailbox `JL_P33_CON=0x00013E08`, `JL_P33_DAT=0x00013E0C`;
  watchdog P33 `0x0080`, reset `P3_PR_PWR=0x00A0` (`:126-140`); `JL_CPU0_WR_LIMIT_EN=0x01EEE348`,
  `JL_CPU1_CTRL=0x01EEE004`, mailbox UBOOT `0x01C7FD80` (`:142-149`).
- **Falhas/depuração**: registradores EMU/dbg citados no código (`0x01EEF1A4` ILAT_CLR,
  `0x01EEE240` DBG_WR_EN unlock `0xE7`, `0x01EEE248` DBG_MSG_CLR, `0x01EEF1C0/1C4` ETM)
  aparecem nos handlers de exceção; o vetor de IRQ fica em `0x01C7FE00` (`custom-fw/src/board/entry.S:131,156-157`,
  `custom-fw/src/board/audio_alnk.c:299`).
- **Mapa de memória do app (`custom-fw/app.ld`)** — regiões com endereços e tamanhos:
  - `XIP 0x02000120 len 0xB0000` (`app.ld:14`) — app no flash; app.bin em flash `0x4120`.
  - `RAMTEXT 0x01C00000 len 0x400` (stub do core 1; texto da UI em `0x01C00400`) (`:15`).
  - `RAMFN 0x01C01000 len 0x1000` (código core 0 em SRAM) (`:16`).
  - `RAM 0x01C08000 len 96K` (`app.ld:17`), `POOL 0x01C20000 len 0x54000`
    (`app.ld:18`).
  - `BLERAM 0x01C74100 len 0x2400` (estado BSS da rádio BLE, esculpido do topo da pilha de
    usuário) (`:19,38`); `FLASHFN 0x01C76500 len 0x800` (driver de flash em SRAM) (`:20`).
  - `NOINIT 0x01C7C000 len 0x3D50` (`:21,41`).
  - Pilhas: `_guard0=0x01C74000`, `_ustack_lo` após `FLASHFN`, `_ustack_top=0x01C7A000`,
    `_sstack_lo=0x01C7A100`, `_sstack_top=0x01C7C000` (`app.ld:42-43`); ASSERTs de não
    sobreposição e `_ustack_top - _ustack_lo >= 0x3000` (`app.ld:50-65`).
  - Pilha do core 1 `.pool.c1stack`: 8192 B + 256 B (`custom-fw/src/board/entry.S:266-274`).
- **Estruturas fixas em SRAM alta** (`custom-fw/src/board/cpu1.c` e correlatos): entrada do
  core 1 em `0x01C7FFF8` (`cpu1.c:10,36`), resultados em `0x01C7CC00` (`cpu1.c:18,40`), bloco
  de black box em `0x01C7C000`, registro de crash em `0x01C7C300` magic `PACR`, banco de
  bench em `0x01C7C250` (`src/board/audio_alnk.c:67-72`), registro de update em `0x01C7FD88`
  (`include/pa_ota_session.h:6-7`), ponteiros BLE em `0x01C7D5D0` (`include/pa_ble_radio.h:30-32`).
- **Placa Pocket AMP** (`custom-fw/include/boards/board_pocket_amp.h`): LCD ST7789 (o
  cabeçalho diz "ST7789 240x240" na linha 3, enquanto `app.ld`/arquitetura citam ST7735S) por
  SPI1 — CS PB1, DC PB5, SCK PB6, SDA PB7, backlight PA9 ativo-baixo (`:18-23`);
  `MADCTL=0x60`, linhas RASET 40..279 (`:25-28`); encoder quadrature PC0/PC1 (`:31`);
  botões ativos-baixo btn0=PH6, btn1=PH8, btn2=PH9, btn3=PA0, btn4=PA1, btn5=PA3 (`:32-37`);
  ADC potenciômetro MASTER no canal 2, bateria no canal 9 (`:39-43`); nome/modelo de
  device-info `"Onyx"` (`:11-16`).
- **Watchdog/P33**: leitura/escrita via mailbox; `JL_P3_WDT_CON=0x80`, `JL_P3_PR_PWR=0xA0`
  (`pa_hw.h:133-140`). `JL_WDT_BASE=0xFFFFFFFF` e clear key `0x5A` são o contrato usado por
  `plat_wdt_feed()` (`pa_hw.h:147-149`). O comentário anota que a versão anterior colidia
  watchdog e Timer4 (`pa_hw.h:151-156`) **[F]**.
- **Observação de pinos**: o driver de flash acessa o chip via SFC (`SFC_CON 0x00040200`,
  SPI0 `0x00011C00`, `IOMAP_CON0 0x0005101C` bit 5, `PORTD 0x500C0/0x500C8`, `CACHE_CON
  0x01EEE008` bit 14) — ver §2/§3 (`custom-fw/src/board/flash_ram.c:25-32`).

## 2. Boot, loader e partições

### 2.1 Caminho de boot do app

- O boot do app é o clássico CRT0 do AC791N em `custom-fw/src/board/entry.S`:
  1. `cli`, carrega `sp=_ustack_top`, `ssp=_sstack_top` (`entry.S:18-20`);
  2. zera `.bss` (`:22-31`);
  3. copia `.ram_text` (Flash→SRAM) (`:33-45`), `.ramfn` (`:47-62`) e `.data` (`:64-79`);
  4. chama `pa_firmware_init` (`:78`);
  5. habilita interrupções globais (`icfg |= 0x100; csync; sti`) e salta para `pa_main_loop`
     (`main.c:1206`; `entry.S:80-89`).
- A exceção é vetor 1 da tabela em `0x01C7FE00`; `pa_fault_entry` salva frame de 64 bytes
  (`entry.S:130-151`). Os 64 vetores restantes têm stubs default `isr_dflt_0..63` que
  registram o índice e desabilitam a fonte (`entry.S:155-194`). O stub do core 1
  (`pa_c1_entry`) arma pilhas e salta para RAM/código (`entry.S:205-245`).
- **Self-rescue**: se o firmware não chegar ao loop principal em 5 s
  (`PA_BOOT_RESCUE_TIMEOUT_TICKS = 5u * PA_TIMER_HZ`), chama `rc_recover_uboot()` para
  entregar o controle ao downloader da mask ROM e preservar o black box em SRAM
  (`custom-fw/src/board/main.c:471-483`). Também há recuperação por combo **HOME+PARA por
  2 s** no caminho de áudio, gravando o marcador `0x52455343` em `0x01C7C3F0`
  (`custom-fw/src/board/audio_alnk.c:239-240`).
- **Probe de flash opt-in**: segurar `<` no power-on dispara a sonda somente-leitura do
  flash (`0x9F` JEDEC, `0x05/0x35` status, `0x0B` fast read em 3 endereços), com resultado em
  `pa_flprobe[]` e diário em `pa_flt_log[0]="FLT1"` (`custom-fw/src/board/flash_ram.c:8-19,44-52`).
  O guard de boot grava `"FLG1"` (`0x31474C46`) em `.noinit.flt`; se uma operação de flash
  travar o boot anterior, o próximo boot bloqueia flash I/O com erro `-8`
  (`flash_ram.c:297-305,324`).

### 2.2 Partições do flash de 1 MB (layout do firmware custom)

Fonte primária: `custom-fw/include/pa_flash_map.h:10-31,46-121`. Chip: SPI NOR 1 MB
(`PA_FLASH_SIZE=0x100000`), setor 4 KB (`0x1000`), página 256 B (`0x100`), JEDEC
`0x856014` (Puya P25Q80) (`pa_flash_map.h:4,46-48`; `RECOVERY.md:49`). A janela XIP mapeia
flash `0x4000` em `0x02000000`, logo `app.bin` em flash `0x4120` = `0x02000120`
(`pa_flash_map.h:50-53`).

| Faixa de flash | Tam. | Conteúdo | Escrita permitida |
|---|---|---|---|
| `0x000000–0x003FFF` | 16 KB | boot record/MBR (`0x0000`), uboot (`0x1000`), tabela JLFS, `isd_config` | **nunca** pelo firmware (`pa_flash_map.h:12,57-58`) |
| `0x004000–0x085FFF` | 520 KB | APP AREA: header `0x4000`, `app.bin` `0x4120` (até 530.467 B no pacote Onyx) | só o pacote escreve (`:13-14`) |
| `0x086000–0x0B3FFF` | 184 KB | janela RW do usuario (46 setores) | **única janela RW normal** (`:15,68-69`) |
| ├ `0x086000` / `0x087000` | 4 KB cada | registro de gabinetes A / B (torn-write safe) | `:115-116` |
| ├ `0x088000` | 4 KB | shared: settings log 2 KB (`0x88000`), registro NAM 1,5 KB (`0x88800`), espelho de trims BLE `0x88D00` (256 B), bond log `0x88E00` (512 B, 8 slots de 64 B) | `:88-101` |
| ├ `0x089000` / `0x08D000` | 16 KB cada | bancos de presets B / A (16 B header + 80×184 B = 14.736 B) | `:83-86` |
| ├ `0x091000–0x0A4FFF` | 80 KB | 10 slots de captura NAM (8 KB cada; WaveNet 7.504 B ou GRU 3.852 B) | `:103-112` |
| └ `0x0A5000–0x0B3FFF` | 60 KB | 15 slots de gabinete (4 KB cada; 1024 taps Q18) | `:114-119` |
| `0x0B4000–0x0B4FFF` | 4 KB | trailer V1.05 em `0xB4FF8` (6 bytes), nunca escrito | `:21` |
| `0x0B5000–0x0BCFFF` | 32 KB | VM do firmware de fábrica (log `55 AA AA 55` em `0xB5000`); só staging de OTA em `0xB8000–0xBCFFF` | exceção OTA (`:22-23,70-73`) |
| `0x0BD000–0x0BDFFF` | 4 KB | BTIF (calibração RF + MAC BLE) | nunca (`:24,62`) |
| `0x0BE000–0x0BEFFF` | 4 KB | USER (calibração de fábrica) | nunca (`:25,63`) |
| `0x0BF000–0x0FAFFF` | 240 KB | bundle de fábrica amp/cab, somente leitura (20×`0x2000` + 20×`0x1000`) | nunca (`:26,64-65`) |
| `0x0FB000–0x0FEFFF` | 16 KB | presets salvos do firmware de fábrica | nunca (`:27`) |
| `0x0FF000–0x0FFFFF` | 4 KB | `save1` (registro de save do stock) | nunca (`:28,61`) |

- **Regra de escrita no device**: `pa_flash_rw_ok(addr,len)` aceita apenas intervalos
  contidos em `[0x86000,0xB4000)` **ou** `[0xB8000,0xBD000)` (`pa_flash_map.h:76-81`).
  O driver `flash_ram.c` roda de SRAM (seção `.flashfn`) com interrupções desligadas e core 1
  parado; operações: 0 read, 1 erase 4K (`0x20`), 2 program page 256 B (`0x02`); comandos
  usados `0x06/0x02/0x20/0x05/0x0B/0x9F/0x35`; comandos proibidos `0x01/0x31/0x11/0xC7/0x60/0xD8/0x52`;
  erros `-1..-8` (`custom-fw/src/board/flash_ram.c:25-32,206,324`; `pa_flash_guard.h`).
  A simulação host usa arquivo `pocket_amp_flash.bin`, env `PA_FLASH_FILE`/`PA_STOCK_BUNDLE` e
  injeção de perda de energia em `spi_nor.c` **[F]** (`custom-fw/src/board/spi_nor.c`).
- **[D] Divergência de documentação**: `ARCHITECTURE.md:543-558` ainda descreve o mapa antigo;
  `RECOVERY.md:49-62` descreve o mapa do **stock** (VM `0xB5000–0xBCFFF`, BTIF `0xBD000`,
  USER `0xBE000`, bundle `0xBF000–0xFAFFF`, banks A `0xFB000`/B `0xFD000`, save `0xFF000`).
  O layout custom acima preserva essas regiões não utilizadas e usa `0x86000–0xB3FFF` como
  loja de usuário; o bundle de fábrica continua em `0xBF000` em ambos. Ou seja, as duas
  descrições são compatíveis quanto ao stock, mas o mapa custom **redireciona** o miolo
  `0x86000–0xB4FFF` antes ocupado pelo app stock (app stock vai até ~`0xB4B93`, conforme
  `pa_flash_map.h:13-14`; `jl_safe_flash.py:70-80` define `APP_AREA_END=0xB5000` e
  `IMAGE_WINDOW=(0x4000,0x86000)`).
- **Loja de preset**: dois bancos alternados (A `0x8D000`, B `0x89000`), 16 KB cada, header
  16 B + 80 registros de 184 B = 14.736 B (`pa_flash_map.h:83-86`).

### 2.3 Loader de atualização Onyx

- O pacote `.fwsc` gerado por `onyx_pkg_make.py` inclui um `loader.bin` próprio, marcado com
  `"ONYX-LOADER-0001"` (16 B), que **não escreve a boot area** (`src/sys/pa_ota_session.c:17`,
  `pa_ota_session.h:6-7`). O loader é embalado como `ota.bin` = cabeçalho JLFS externo (32 B,
  `attr 0x41`, nome `usb_hid_ota.bin`) + cabeçalho interno (32 B, load addr
  `0x01C0A800`) + blocos `[clen u32][dlen u32][LZ4 block]` com `dlen=4096` (último menor),
  compressão mínima LZ4 block implementada em `custom-fw/tools/lz4blk.py:1-6,18-56,52-82`
  e montagem em `custom-fw/tools/onyx_pkg_make.py:145-168`. Limite de imagem do loader
  `0x14000` e `LOADER_MAX = 0x5000 - 0x200` (`onyx_pkg_make.py:34,150-160`).
- A sessão OTA em runtime (ver §4.5 e §6) grava o loader em 5 setores `0xB8000–0xBCFFF`,
  checa o record em `0xBCF00` (`PA_OTA_RES = PA_OTA_AREA + 0x5000 - 0x100`) e o record de
  update em RAM `0x01C7FD88` (`pa_ota_session.h:23-26`; `pa_ota_session.c:419-429`).

## 3. Formatos de firmware e backup (byte a byte)

### 3.1 `.bin` (app.bin) e imagem completa de 1 MB

- `app.bin` é o `.text` extraído do ELF (`objcopy -O binary -j .text`), linkado em
  `0x02000120`; o `.text` inclui `.ram_text/.ramfn/.c1_text/.flashfn` carregados via LMA
  no XIP (`custom-fw/Makefile:146-148`; `custom-fw/app.ld:25-41`; `custom-fw/build.ps1:318-339`).
- `build_full_flash_image.py` monta uma imagem de 1.048.576 B a partir do `flash.bin` contido
  no `.ufw`: MBR, uboot e app.bin nos offsets do entry `flash.bin`; todo o resto `0xFF`
  (`custom-fw/tools/build_full_flash_image.py:3-4,14-29`). É a imagem de flash simulada do
  emulador **[F]**.

### 3.2 `.ufw` (container JieLi)

- Cabeçalho de 64 B **ofuscado por XOR de fluxo** com chave inicial `0xFFFF`, polinômio
  `0x1021` (`xor_header`, `pack_ufw.py:66-71`); `pack_ufw.py` valida:
  - `u16 h_crc` em `+0` = CRC16-CCITT(XMODEM, init 0) sobre `head[2:64]` (`pack_ufw.py:126-134`);
  - `u16 t_crc` em `+2` = CRC sobre a tabela de entradas (`:128,143-145`);
  - `u32 file_len` em `+4`, `u16 count` em `+8` (`:129-130`); chip ASCII em `[16:32]`
    (`"AC791N"`, `:131`; `onyx_pkg_make.py:178-179`);
  - campos extras escritos pelo empacotador: `u16 0x0004` em `+10`, `u16 0x0200` em `+12`
    (`onyx_pkg_make.py:183`).
- Tabela em `+64`, `count` entradas de **80 B** (`0x50`), cada uma também XOR-fluxo com
  `0xFFFF` (`pack_ufw.py:143-155`; `onyx_pkg_make.py:170-190`). Campos da entrada:
  `u16 type` (+0), `u16 index` (+2, escrito por `onyx_pkg_make`), `u16 crc16` (+4),
  `u16 zero` (+6), `u32 offset` (+8), `u32 size` (+12), `u32 aligned_size` (+16, `(size+31)&~31`),
  `u32 encrypted` (+24), nome NUL-padded em `[64:80]` (`pack_ufw.py:149-155`;
  `onyx_pkg_make.py:170-180`). Entry type 0 = `flash.bin`, type 100 = `ota.bin`
  (`onyx_pkg_make.py:169`). O offset do primeiro payload é alinhado a 256 B a partir de
  `0x400` (`onyx_pkg_make.py:172-173`).
- CRC de entrada só é verificado quando `encrypted == 0` (`pack_ufw.py:157-158`). O editor
  web identifica `.ufw`/`.fwsc` por essa estrutura e extrai `flash.bin` (`custom-fw/web/Onyx_Web_Editor.html:505-553`).

### 3.3 `.fwsc` (wrapper M-VAVE)

- Envolve o `.ufw` inserindo **20 bytes marcadores** após cada bloco de 47 bytes nos
  primeiros 960 bytes (20×(47+1)); do byte 960 em diante o conteúdo é o `.ufw` cru
  (`pack_ufw.py:90-116`; `ota_host_pc.py:15`).
- Marcador = `encode_marker(target_name)`: `c[i] = (name[i] + i + 1) & 0xFF` para os
  caracteres do nome-alvo (`FWSC_TARGET = "Pocket AMP_105"`, `pack_ufw.py:30`), preenchido
  até 20 bytes com `0x7D` (`}`) indicando fim do nome (`pack_ufw.py:90-104`). Nome >20 chars
  ou caractere que codifique `0x7D` é recusado (`pack_ufw.py:198-201`). O unwrap reconstrói o
  `.ufw` e o nome do produto (`pack_ufw.py:90-104`).
- O editor web faz o mesmo desempacotamento em JS (`Onyx_Web_Editor.html:505-506`) e o
  `ota_host_pc.py:15` remove os 20 marcadores por offset fixo antes de servir o pacote.

### 3.4 App area codificada (SFC) e tabela JLFS

- A app area é o bloco de flash `0x4000..(fim)` (até `0xB4FFF` no layout de fábrica; em
  pacote Onyx termina antes de `0x86000`) (`custom-fw/tools/jl_app_area.py:5-12,37-38`;
  `onyx_pkg_make.py:7-10`).
- **Codificação SFC**: para cada bloco de 32 B no endereço A:
  `key = 0x980F ^ (((A - 0x4000) >> 2) & 0xFFFF)`; o byte `i` recebe XOR com `key & 0xFF` e
  `key = (key<<1) ^ (0x1021 se bit15)` (`jl_app_area.py:8-11,36,63-86`; `onyx_pkg_make.py:49-66`).
  `CHIP_KEY = 0x980F` (`jl_app_area.py:36`; `pack_ufw.py:23`).
- **Tabela de arquivos**: começa em `+0x000`, `TABLE_SIZE=0x120`, entradas de **32 B**
  (`ENTRY=32`), little-endian, formato `<HHIIBBH16s>`:
  `u16 head_crc` (CRC dos bytes 2..31), `u16 data_crc`, `u32 offset` (relativo à área),
  `u32 size`, `u8 attr`, `u8 res`, `u16 index`, `char name[16]` (`jl_app_area.py:14-27,39-41,90-100`).
  CRC = CRC16-CCITT/XMODEM init 0 (`jl_app_area.py:14,53-56`).
  Entradas conhecidas: `app_area_head` (+0x000, size = fim do último arquivo, data_crc cobre
  `+0x20..fim`), `app.bin` (+0x020, offset `0x120`), `cfg_tool.bin`, regiões `VM`,
  `PRCT`, `BTIF`/`USR`/`OTP` descritores e `key_mac` (`jl_app_area.py:14-21`;
  `onyx_pkg_make.py:108-131`; `RECOVERY.md:50-61`).
- Em pacotes Onyx (`onyx_pkg_make.py:96-143`): `app_area_head` tem `data_crc` sobre
  `area[32:blk]` com `blk = 0x120 + len(app) + len(cfg_tool)`; após `cfg_tool` vêm a
  árvore `cfg` (com `cfg/eq_cfg_hw.bin` em `offset 0x40`) e descritores de região `VM`
  (`0xA5000` tam `0x18000`), `PRCT` (0..`0xA5000`), `BTIF` (`0xBD000`, 4 KB), `OTP`
  (`0xBE000`, 4 KB), `USR` (`0xBF000`, `0x40000`) (`onyx_pkg_make.py:123-135`).
  O limite de app para o pacote Onyx é `0x86000 - 0x4000`, e `APP_SLOT_MAX = 531.673 B
  (0x81CD9)` descontados tabela `0x120`, `cfg_tool.bin` 383 B, tabela EXT 0x80 B e 8 B do
  trailer (`pack_ufw.py:26-30`; `jl_app_area.py:171-235`).
  O `app_area_head` gerado por `onyx_pkg_make.py` aponta `0x02000120` (`area[0:32]`,
  `onyx_pkg_make.py:133-134`), e o campo `cfg_tool` é o binário SDK (383 B) seguido da tabela
  `EXT_RESERVED` de `0x80` B e dos 8 bytes do trailer V1.05 **[F]** (`pack_ufw.py:26-30`).
- `jl_app_area.py` também sabe **decodificar** uma imagem (`decode_area`, `check_area`,
  `build_area`) e substituir `app.bin` preservando `cfg_tool.bin`, árvore `cfg` e `EXT_RESERVED`
  (`jl_app_area.py:114-180`). `pack_ufw.py` aceita template `.fwsc` e valida tamanho/fill/head
  (`pack_ufw.py:180-305`).

### 3.5 Pacote Onyx completo (`onyx_pkg_make.py`)

Estrutura do `flash.bin` (limite `FLASH_SIZE = 0xA5000`, cabeçalho+app) (`onyx_pkg_make.py:30-37`):
- **head `[0, 0x4000)`**: header de 16 B `FLASH_HDR` + CRC (`:37,107`), SPL `uboot.boot` em
  `0xA0` (Apache-2.0, do SDK JieLi), `isd_config.ini` (`key_blob` + `"[ONYX]\r\n"`), entradas
  JLFS `uboot.boot`, `isd_config.ini` (`attr 0x02`), `app_dir_head` (`0x4000`), `key_mac`
  (`0xFF000`, 4 KB); tudo ENC-0xFFFF por bloco de 32 B (`:99-113`). O head nunca é escrito pelo
  loader Onyx (`onyx_pkg_make.py:7-8`).
- **app area** (`0x4000` até `AREA_END_MAX = 0x86000`): ver §3.4 (`:12,95-143`).
- **ota.bin**: loader LZ4 (§2.3) (`:13,145-168`).
- **`.ufw`**: entradas `flash.bin` (type 0) e `ota.bin` (type 100), tabela de 0x400; produto
  `Pocket AMP_<n>` (até 20 chars) via wrapper `.fwsc` (`:169-207`).
- **Arquivos SDK**: `get_sdk_files.py` baixa `uboot.boot`, `cfg_tool.bin`, `cfg/eq_cfg_hw.bin`
  de URL `gitee.com/Jieli-Tech/fw-AC79_AIoT_SDK` em commit fixo `5fa84a9b...` com SHA-256
  pinado (`custom-fw/tools/get_sdk_files.py`; `onyx_pkg_make.py:14-15,88-94`).
  `build_full_flash_image.py` e o `main` de `pack_ufw.py` completam o ferramental.
- **Release 1.19**: `docs/firmware/Onyx_1.19.bin` = 324.956 B, `Onyx_1.19.fwsc` = 685.381 B,
  com `SHA256SUMS`, `NOTICE.md` e `LICENSES/` (`custom-fw/release/Onyx_1.19/SHA256SUMS`;
  `build.ps1:249-271,388-404`).

### 3.6 Formatos de dados de usuário e backup

- **Banco de presets stock (`.abkx` / 92 B)**: 80 registros de 92 bytes + trailer de 10 B
  `PATCHEND` + 2 bytes; último byte `0x45` (`E`) quando escrito pelo app, `0x00` em bancos
  stock-shipped (aceitar ambos — D7). Tamanho total 7.370 B (`custom-fw/MIDI-MAP-CUSTOM.md:157-175,343`).
  Layout: `0x14..` seis `u16le` por módulo (FX `0x14`, AMP `0x20`, MOD `0x2C`, DLY `0x38`,
  REV `0x44`, CAB `0x50`) (`MIDI-MAP-CUSTOM.md:159-170`). Bytes livres (13 B) documentados
  para a extensão `PA-EXT v1` (`0x2A,0x2B,0x36,0x4E,0x56,0x58,0x5A` + altos) (`:175-219`).
- **Registro interno de preset (`pa_preset_t`)**: 164 B, magic `"PMP2"` (`0x32504D50`) em
  `custom-fw/tools/mvave_device.py:71-77,296-345`; CRC32 em `+160` sobre `[0:160]` (`:345`).
  Campos vistos: order[8] em +40, amp/cab idx +48/49, preset_vol +50, types[8] +52, stomp[4]
  +60, bpm u16 +32, genre +34, custom cab idx/blend +35/36, input trim +37, gate +38,
  slot mask +39 (`mvave_device.py:327-345`).
- **Backup do editor web** (`pocket-amp-backup`, versão 1): JSON com regiões críticas lidas
  por `PA_CMD_PA_FLASH` (`0x84`), incluindo `0x0BD000` (BTIF), `0x0BE000` (USER),
  `0x0FF000` (`key_mac`) e `0x0BF000` (bundle); identidade = hex concatenado das três
  primeiras (`Onyx_Web_Editor.html:124-125,693-756`). O backup leva ~60 KB e <1 min
  (`:125`); o gate de flash exige backup desta unidade ou aceite explícito (`:752-756`).
  Presets: backup JSON `pocket-amp-presets` v1 com 80 registros de 164 B (`:572-684`).
  `.abkx` do app stock também é importado e convertido no browser (`:108-112,684`).
- **Capturas NAM e cabines**: captura NAM = WaveNet A2-Lite 7.504 B ou GRU 3.852 B
  (`pa_flash_map.h:103-104`; `tools/pa_import.py:61-65`); GRU embutido no struct de runtime
  `pa_nam_model_t` de `0xFC8` (4.040 B), Q21 (`scale = 2^21-1`), tag `LMT` (`0x00544D4C`) em
  `+0x183C`/am4 `+0x1EBC`, `h_state` em offset 3520 (`tools/pack_nam_am3.py:23-27,73-145`).
  Gabinete: 1024 taps Q18 (`2^18`), referência L2 `CAB_REF_L2_Q18=400150.0`, até 20 NAMs
  (10 em flash) e 40 cabines (15 em flash) (`pa_import.py:42-43`; `pack_nam_am3.py:23-24`;
  `pa_flash_map.h:103-106,114-119`). `pa_import.py` gera `src/sys/pa_user_embedded.inc`
  embutindo capturas no binário (`pa_import.py:127-169`).
- **Dump de flash**: 1.048.576 B; `pa_transporter.py dump` lê duas vezes e compara
  (`tools/pa_transporter.py:197-231`); `qa_recovery.py verify` registra baseline no ledger
  (`tools/jl_safe_flash.py:17-32`). Backup do dongle/`RECOVERY.md` exige dump duplo idêntico
  (`RECOVERY.md:88-97`).

## 4. Protocolo SysEx/USB (tabela de comandos)

### 4.1 USB composto

- Descritor USB (`custom-fw/include/pa_usb_desc.h`): VID `0x1209`, PID `0x0001` (pid.codes
  TEST id), `bcdDevice 0x0101`, EP0 64 B, configuração total 288 B (`:24-33`); 5 interfaces:
  UAC1 (0..2) com EP3 OUT/IN isochronous `maxp=294` (48 kHz: 48 amostras; 44,1 kHz 264/270)
  (`:24-25,54,61`) e MIDI (3..4) com EP1 OUT/IN bulk 64 B (`:74-76`). Endpoints MIDI:
  IN `0x84`, OUT `0x04`; áudio IN `0x83`, OUT `0x03` (`custom-fw/include/pa_usb_ble.h:29-35`).
- Controlador USB: bloco `0x00016800`, EP3 DMA `0x16850`, EP4 DMA `0x16854`, FIFO EP0
  `0x16020`, base MUSB `0xB080` (`pa_usb_ble.h:21-24`); driver polled, sem IRQ, com SIE
  acessado por porta indireta (`CON1 = (reg<<8)|valor`, bit 15 de espera)
  (`custom-fw/src/board/usb_dev.c:5-19`).
- MIDI USB: pacotes de evento de 4 bytes; `pa_usb_midi_rx_packet` alimenta o ring de 512 B
  (`usb_ble.c:21-30,229-244`); TX converte bytes em pacotes de evento (`usb_ble.c:246-283`).
  Eventos MIDI decodificados viram fila `pa_midi_ev_t` com 32 entradas (`pa_usb_ble.h:36-63`;
  `usb_ble.c:137-226`).
- OTA e "enter upgrade" usam SysEx MIDI (não o canal de comandos interno):
  - query de identidade `F0 00 32 45 00 00 00 40 7F F7` → bloco de ID de 34 bytes
    (`00 59 11 len24 identidade zeros sum`) (`pa_protocol.h:60-61`; `ota_host_pc.py:18,36-39`;
    `Onyx_Web_Editor.html:397-410`);
  - upgrade `F0 22 24 35 7F F7` (e variante `7D` para entrar no download mode da mask ROM)
    (`custom-fw/tools/enter_download_mode.py:20-24,53-54`; `ota_host_pc.py:25`);
  - flag de reboot `PA_OTA_REBOOT_MAGIC = 0xA5` só é aceita com frame real
    (`pa_usb_ble.h:26-27`; `usb_ble.c:285-296`).

### 4.2 Enquadramento SysEx (canal de comandos principal)

- Wire: `F0 <packed> F7` com **8→7 bits LSB-first** (USB MIDI só entrega 7 bits; o parser
  desempacota antes de interpretar) (`custom-fw/include/pa_sysex.h:6-12,30-39`;
  `custom-fw/src/sys/sysex.c:488-530`). Buffer máximo de um frame empacotado: `SX_PACK_MAX=384`
  (`sysex.c:47-50`).
- Frame interno: `00 59 <cmd:u8> <len:u24le> <payload[len]> <chk>`, com
  `chk = ~(sum(cmd + len[0..2] + payload)) & 0xFF` (`pa_protocol.h:9-12`;
  `pa_sysex.h:11-16`; `sysex.c:581-595`; `mvave_device.py:84-109`).
- Payload máximo: `PA_SYSEX_MAX_PAYLOAD = 256` (`pa_sysex.h:28`); parser é FSM
  `SX_IDLE..SX_END` (`sysex.c:18-27,533-595`). Respostas usam a mesma construção
  `pa_sysex_build_frame(type, data, len)` (`sysex.c:597+`).
- Upload staging: `PA_UPLOAD_BUFFER_SIZE = 8192` no device e 32768 em host/emulador/WASM
  (`pa_sysex.h:49-53`); sessão `pa_upload_session_t {armed, target_type, target_slot, status,
  declared_len, rx_bytes, buffer[]}` (`pa_sysex.h:61-69`).

### 4.3 Tabela de comandos internos (`pa_protocol.h:16-35`)

| Cmd (dec) | Nome | Direção | Payload / comportamento | Reply |
|---|---|---|---|---|
| 1 | `DEVICE_INFO` | host→dev | handshake; texto `name=Onyx,model=Onyx,id=1,type=1,version=119,size=N` (`sysex.c:133-146,380-388`) | type `0x29` (`41`) |
| 17 | `DEVICE_INFO_17` | host→dev | idem cmd 1 (handshake do editor) (`sysex.c:380-388`) | `0x29` |
| 18 | `DESCRIPTOR_18` | host→dev | descritor `PD01` de 13 B (`desc[4]=1,[6]=8,[7]=16`) (`sysex.c:389-399`) | `0x02` |
| 21 | `DRAIN_21` | host→dev | drena o ring comum; responde record de 8 B constante (`sysex.c:455-460`) | `0x02` |
| 23 | `READ_RECORD` | host→dev | record de 8 B constante (`0,0,0,0,50,100,0,0`) (`sysex.c:151-161,400-404`) | `0x29` |
| 24 | `READ_BLOCK` | host→dev | bloco de 16 B constante (`sysex.c:163-170,405-409`) | `0x02` |
| 25 | `WRITE_BEGIN` | host→dev | `[decl_len u24le, target u8, slot u8, inline opcional]`; sem target assume NAM (D3) (`sysex.c:342-372`; `MIDI-MAP-CUSTOM.md:125`) | `0x64` + `0x32/0x31` ack |
| 34 | `WRITE_CHUNK` | host→dev | corpo em chunks; chunk vazio só consulta `rx_bytes`/estado (`sysex.c:468-484`) | `0x64` |
| 35 | `READ_35` | host→dev | resposta de leitura; bloco de 16 B constante (`sysex.c:461-467`) | `0x02` |
| 48 | `COMMIT` | host→dev | commit explícito da transferência armada (também auto-commita ao completar) (`sysex.c:373-379`) | `0x64` |
| 80 | `PA_STATE` | host→dev | sem payload; record de 128 B (`PA_STATE_REC_SIZE`) (`sysex.c:410-414`; `pa_sysex.h:71-89`) | `0x60` |
| 81 | `PA_NAMES` | host→dev | `[kind, start]`; resposta `[kind,total,start,n,first_user]` + `n` nomes de 16 B (`sysex.c:435-438`; `pa_sysex.h:83-84`) | `0x61` |
| 82 | `PA_USER` | host→dev | `[op,kind,index,name…]`: op 0 delete, 1 rename, 2 clear-all; kind 0 NAM, 1 CAB (`sysex.c:439-454`; `pa_sysex.h:85`) | `0x62` `[op,kind,index,result]` |
| 83 | `PA_PRESET` | host→dev | `[index 0..79]` → `[index,status]+pa_preset_t` (status 0 válido, 1 ilegível) (`sysex.c:425-434`; `pa_protocol.h:33,50`) | `0x63` |
| 84 | `PA_FLASH` | host→dev | `[addr u32le, len 1..128]` → dados read-only (`sysex.c:415-424`; `:32`) | `0x65` `[addr u32, len, status, data]` |
| 12 | `CONFIG` | host→dev | declarado; **sem handler no dispatch** (payload/uso desconhecidos) (`pa_protocol.h:18`; D1) | — |
| 13 | `ACK` | host→dev | 13/21/26/30 acknowledge comum; não tratado como comando próprio | — |
| 16 | `DSP_PARAM_SET` | host→dev | declarado; **sem handler** no dispatcher (`pa_protocol.h:19`; D1) | — |

- **Respostas tipadas** (`pa_protocol.h:37-51`): `0x32 ACK_WRITE`, `0x31 ACK_SESSION`,
  `0x29 DEVICE_INFO` (41), `0x02 BLOCK`, `0x22 BLOCK_TAG`, `0x0B RECORD_TAG`,
  `0x60 PA_STATE`, `0x61 PA_NAMES`, `0x64 PA_UPLOAD`, `0x65 PA_FLASH`, `0x63 PA_PRESET`,
  `0x62 PA_USER`.
- **`PA_CMD_PA_STATE` (128 B)** — offsets (`pa_sysex.h:71-89`):
  `0` versão 1; `1` view; `2` preset idx; `3` flags (b0 stomp, b1 tuner, b2 groove, b3
  loopback USB, b4 stereo cab); `4` preset vol %; `5` output level %; `6..21` nome (16 B
  NUL); `22..85` 8 slots (ordem DYN DRV AMP CAB EQ MOD DLY REV), **8 B cada**:
  `[on, type, knob0..5 %]`; `86` input gain dB+12; `87` gate dB+80; `88` output type;
  `89` cab on line; `90` limiter; `91` fizz filter; `92` stereo width; `93` routing;
  `94` balance+50; `95` EQ global on; `96..100` 5 bandas dB+12; `101` referência do tuner
  (Hz-430); `102` tuner mute; `103` Bluetooth mode (0 off, 1 BLE, 2 BLE+A2DP); `104`
  brilho; `105` home view; `106..107` BPM u16le; `108` groove pattern; `109` groove vol %;
  `110` drums on; `111..114` mapa stomp (VOL-, VOL+, <, >); `115` capturas armazenadas;
  `116` cabine RAM carregada; `117..124` ids da cadeia em ordem; `125` cabines armazenadas;
  `126` slots livres de captura (de 16); `127` slots livres de cabine (de 15).

### 4.4 Sessão de upload (cmd 25 / 34 / 48)

- Targets (`pa_sysex.h:41-47`): `0 PRESET`, `1 NAM`, `2 CAB`, `3 SETTINGS`,
  `4 PRESET_RESTORE`.
- Cmd 25: `[decl_len u24le, target, slot, inline opcional]`; se faltar target, NAM por
  omissão (D3) (`sysex.c:342-372`; `pa_sysex.h:86-88`). Slots especiais: NAM `0xFF` = primeiro
  livre; CAB `0xFF` = primeiro livre, CAB `0xFE` = cabine **live em RAM** (mesmo fade de troca
  de modelo; some no próximo cab ou power-off) (`pa_sysex.h:86-88`).
- O `commit_upload_session()` (`sysex.c:197-327`) valida:
  - NAM: blobs WaveNet/GRU com magia `WAVE` (type 1) e tamanhos aceitos;
  - CAB: taps Q18 int32LE, 16..1024, normalizados in-place; `0xFE` vai para RAM via
    `pa_audio_core_load_user_cab`;
  - SETTINGS: validado/clampado e salvo via `pa_settings_save`;
  - PRESET: exige magic `PMP2` + CRC e tamanho 164 B; `PRESET` (editor) vs
    `PRESET_RESTORE` (preserva seq/EMPTY);
  - flags do cabeçalho de cabine: bit0 cab baked, bit1 makeup presente, bits 8..15 makeup
    signed quarter-dB (`Onyx_Web_Editor.html:318`).
- `upload_ack(state)` responde `0x64 [rx_bytes u24le, state]`: `0` recebendo, `1` completo e
  armazenado, `2` completo recusado, `3` nenhuma transferência aberta (`pa_protocol.h:48`;
  `sysex.c:193-195,468-484`). Todo chunk é respondido; chunk vazio só pergunta o estado para
  retomada (`sysex.c:484`). O commit também ocorre automaticamente ao atingir `declared_len`
  (`sysex.c:368,481`).

### 4.5 Sessão OTA e download mode (ver também §6)

- `check_ota_special_sysex` reconhece os frames `F0 00 32 45 …` (query) e
  `F0 22 24 35 7F/7D` (update / enter download) e responde em USB e BLE
  (`usb_ble.c:285-296`; `pa_protocol.h:60-61`). O frame `0x7F` arma
  `ota_session_pending`; `0x22 24 35 7D` coloca o device em ROM download mode.
- A sessão (`custom-fw/src/sys/pa_ota_session.c:1-448`):
  1. firmware envia `0x30` read requests ao host (cmd `0x30`, formato
     `[0,0x59,0x30,len u24,type u8?,addr u32,len u16,data…]`; host responde com pacote
     `[0,0x59,0x30,len+8…]`, checado em `ota_take()` e `ota_read()`);
     `ota_send_msg(0x30, q, 8)` e `ota_send_msg(0x11, id, 27)` (identidade `Pocket AMP_105`)
     (`pa_ota_session.c:15-18,126-131,153-180`; `ota_host_pc.py:33-40`);
  2. timeout global de 120.000 ms (`:383`) e 3 tentativas × 5 s por leitura (`:153-160`);
  3. estágio do loader nos 5 setores `0xB8000..0xBCFFF` com gravação/leitura de volta por
     página (`:291-343`);
  4. após `"success"` lido de `0xE0000000`/`0xF0000000` (`:354`; `ota_host_pc.py:35`), grava
     `UPDATA_PARM` (112 B) em `PA_OTA_RES=0xBCF00` e RAM `0x01C7FD88`, com magias
     `0x5A0D/0x5A01/0x5441` em +2/+4/+6, identidade `"ota-Pocket AMP_105"` em +8 (até 63 B),
     `PA_OTA_AREA` em +72 (`:379-406`);
  5. o record tem um JLFS head `"LOADER.BIN"` de 32 B em `PA_OTA_AREA` (`:243-260`);
  6. o loader Onyx é reconhecido pela marca `"ONYX-LOADER-0001"` (16 B) e `+0x24 ≤ 0x14000`
     (`:308-312`), pulando a checagem da boot area (`:17`).
- **Discrepância [D]**: o comentário do loader diz escrever a app area `[0x4000, 0xA5000)`,
  mas o pacote Onyx termina antes de `0x86000` e a área stock vai até `0xB4FFF`
  (`onyx_pkg_make.py:7-10`; `RECOVERY.md:49-56`). O `pa_flash_map` do firmware limita a
  escrita de app ao `IMAGE_WINDOW (0x4000,0x86000)` para pacotes custom (`jl_safe_flash.py:79-80`),
  enquanto o restore stock cobre `0x4000..0xB4FFF`. Inferência: o loader respeita o tamanho
  real da imagem empacotada; o comentário está impreciso.

### 4.6 Canal de diagnóstico `0x7D`

- Cabeçalho (`custom-fw/include/pa_diag.h:5-34`; `src/sys/pa_diag.c:29-147`):
  - fabricante SysEx `0x7D`; framing próprio **sem** `00 59`, também 8→7 packed:
    - `7D 01 <addr u32le> <len u16le>` = flash read → `7D 81 <len u16> <addr u32> <data>`;
    - `7D 02 <addr u32> <len u16>` = RAM read somente-leitura em `0x01C00000–0x01C7FFFF`
      (`PA_DIAG_RAM_LO/HI`) → `7D 82` idem;
    - `7D 03 <op u8: 0 read, 1 write> <value u32>` = perfil de experimentos BLE →
      `7D 83 <u32>` (hook `pa_ble_radio_profile`) (`pa_diag.h:28-31`;
      `ble_radio.c:211-215`);
  - resposta limitada a `PA_DIAG_MAX_REPLY=256` B por frame; leitura recusada/falha responde
    `len=0xFFFF` (`pa_diag.h:11,33-34`; `pa_diag.c:65,80-108`).
- Ferramentas: `hw_test.py` (ping/state/smoke/stress/black box), `ble_diag_decode.py`
  (decodifica bloco de instrumentação BLE de 2456 B, magic `"BLDG"` = `0x47444C42`,
  `ble_diag_decode.py:6-50`; `pa_ble_diag.h:26,69`), `jl_ram_read.py` (via ROM download),
  `mvave_device.py` (cliente SysEx completo read/upload), `ble_editor_pc.py`.

### 4.7 Controles MIDI (CC/PC/NRPN) — resumo operacional

Fonte: `custom-fw/MIDI-MAP-CUSTOM.md:25-110`; implementação `custom-fw/src/board/usb_ble.c:137-226`;
mapa de handlers em `include/pa_usb_ble.h:36-63`.

- **Program Change** (qualquer canal): PC 0..79 = preset (`bank = pp/4 + 1`, slot A–D)
  (`MIDI-MAP-CUSTOM.md:38-41`).
- **CC**: 7 = volume do preset; 20..27 = toggle dos 8 módulos (tradução por
  `k_cc_module_slot`, inclui DRIVE=26, EQ=27; ordem DYN, DRIVE, AMP, CAB, EQ, MOD, DLY, REV);
  28..35 = liga/desliga módulos; 64 = HOME, 65 = click PARA, 66/67 = encoder CCW/CW;
  80/81 = próximo/anterior preset; 85 = tuner; 86 = groove play/stop; 87 = play mode;
  88 = salvar preset; 102..118 = knobs diretos; 90/91 = bench. Valor `≥64` age em toggles
  (`MIDI-MAP-CUSTOM.md:43-82`; `usb_ble.c:144-203`).
- **NRPN** (CC 99/98 + CC 6/38; CC 101/100=127 limpa seleção): módulos 0..7 knobs p0..p5
  ou `0x60..0x65`, `0x40` tipo, `0x41` enable; módulo 8 GLOBAL 0..17, módulo 9 GROOVE 0..4,
  módulo 10 PRESET 0 (volume) e 3..6 (`MIDI-MAP-CUSTOM.md:84-109`; `usb_ble.c:153-165`).
- **Propostas não implementadas**: `PA-EXT` (`0x40..0x48`), NRPN PRESET 1/2, CC 119
  (`MIDI-MAP-CUSTOM.md:32-34,131-150`). O dispatcher atual de `sysex.c` não trata `0x40..0x48`
  (ver §9).

## 5. BLE

- **Stack**: Optimist BLE (`custom-fw/third_party/optimist_ble`), upstream commit
  `fcdc4881e8788365c62ea8be7fa11b4d82966bac`; `src/`, `hal/fm1_ble*.h`, `tests/`, `docs/` sob
  `GPL-3.0-only OR MPL-2.0`, `hal/ble_rf_tables_v15.h` sob `Apache-2.0`
  (`custom-fw/third_party/optimist_ble/README.md:3-6`). Compilado só com `PA_BLE=1`
  (`custom-fw/include/pa_config.h:67-74`; `Makefile:9,16`; `build.ps1:43-48`).
- **Quando liga**: somente se solicitado no power-on — botões VOL+ e VOL− segurados
  (`(buttons & 0x07)==0x06`) ou `PA_BLE_AUTOSTART=1`; sem calibração de rádio resultante
  dos trims do flash (`ble_trims_unit.h`/log stock `0xB5000`/espelho `0x88D00`) o estado
  falha com `PA_BLE_E_NO_TRIMS` (`src/board/ble_radio.c:7-8,105-120,457-497`;
  `pa_flash_map.h:97-98`). Fonte dos trims: 1 lido do flash, 2 compilado, 3 espelho
  (`ble_radio.c:106`).
- **Identidade/adv**: nome `"Onyx_BLE"` (`ble_radio.c:52`), intervalo de advertising
  `400 × 0.625 ms = 250 ms` (default do stack 100 ms; mais lento reduz IRQs de scan request
  competindo com o áudio) (`ble_radio.c:54-55`). Endereço estático fixo por unidade =
  FNV-1a sobre os registros de calibração com salt `"PocketAMP-BLE-addr-v1"` (bits altos 11;
  Core Vol 6 Part B 1.3.2.1) (`ble_radio.c:132-139`).
- **Bonding**: responder com Just Works + LE legacy + link encryption; chaves mantidas em
  RAM no power-on e persistidas no bond log do shared sector (`ble_radio.c:57,271-297`;
  `pa_flash_map.h:99-101`). Central = 0 (periférico).
- **GATT BLE-MIDI 1.0**: serviço `03B80E5A-EDE8-4B33-A751-6CE34EC4C700`; característica
  `7772E5DB-3868-4112-A1A9-F2669D106BF3` (notify + write-without-response; Write Request
  também aceito); CCCD `0x0073` (`MIDI-MAP-CUSTOM.md:27`;
  `third_party/optimist_ble/docs/BLE-STACK.md:74-75`; `ble_att.c:9,22`).
- **BLE-MIDI framing** (`src/board/ble_midi.c`; `include/pa_usb_ble.h:70-80`):
  - unframe: `[header][timestamp][message]`; timestamp no meio de SysEx vira estado
    `BLE_TS_SYSEX/BLE_TS_MSG`; bytes são empurrados ao mesmo ring do USB
    (`ble_midi.c:4-27,37-132`; `usb_ble.c:298-318`);
  - tx stream: MTU default 23 (mínimo ATT); cabeçalho `0x80|(ts>>7)`, timestamp
    `0x80|(ts&0x7F)`; `BLE_TX_MAX_PKT=68` (`ble_midi.c:138-161`; `usb_ble.c:55-62,97`);
  - `mvave_device.py:150-296` traz implementação Python de pack/unframe para testes.
- **Status/diagnóstico**: bloco `s_st` com `PA_BLE_ST_WORDS = 145` palavras; magic `"BLE1"`
  (`0x31454C42`) no word 0, estado, step/breadcrumb, erros, start ms/us, botões, contadores
  de adv/RX/IRQ, cópia de `fm1_ble_rf_stat`, VCO/PLL, 72 palavras de snapshot de registros
  (`0x2FC00..`, `0x28000..`, `0x11900..`) (`src/board/ble_radio.c:158,227-251,457-476`;
  `include/pa_ble_radio.h:34-46,181`). Bloco anterior em `.noinit.ble_prev` detectado por
  `PREV` (`0x56455250`) (`ble_radio.c:165-168,457-462`).
- **Bloco de ponteiros** em `0x01C7D5D0` (`PA_BLE_PTR_ADDR`): `[0] "BLEP"` (`0x50454C42`),
  `[1]` endereço de `s_st`, `[2]` contadores do stack (`ble_dg`, magic `"BLEL"`),
  `[3]` breadcrumb, `[4]` tamanho de `ble_dg`, `[5]` `s_prev`, `[6]` flags de trims + nº de
  words (`PA_BLE_ST_WORDS<<8`), `[7]` botões do boot (`ble_radio.c:241-251`;
  `pa_ble_radio.h:30-32`).
- **Layout `ble_dg`**: `custom-fw/tools/ble_diag_layout.json` define `sizeof=2380`,
  `ring=32`, `pdus=64`, `last=8`, `ev_size=8`, `pdu_size=16`, offsets `ev=244`, `pdu=1180`,
  magia em 0, além de contadores `adv_starts/adv_events/adv_rx/scan_req/adv_drop/
  busy_timeouts/cind_*/evt_irqs/rx_irqs/conn_events/tx_*/ctl_rx_n/att_rx_n`, histograma de
  ISR e razões de fechamento (`ble_diag_layout.json`; `ble_diag_decode.py:6-50`). O bloco de
  2456 B `"BLDG"` é o decodificado por `ble_diag_decode.py`, distinto do `ble_dg` de 2380 B
  do stack — **[D] cuidado**: são dois layouts diferentes (`ble_diag_layout.json` vs
  `pa_ble_diag.h:26,69` + `ble_diag_decode.py:14-18`).
- **Proteção de IRQ**: guarda contra "tempestade" de interrupções que esgotaria o loop
  principal e o watchdog de 8 s (`ble_radio.c:170-207`). O perfil de 6 bits é lido/escrito
  por `7D 03` (`ble_radio.c:211-215,468`), com bits nomeados `NO_ENC, CHM_LATE, CI30, WIDEN2,
  UPD_LATE, HW_REMAP, VENDOR_WIN` (`ble_diag_decode.py:19`).
- **Rádio**: tabelas `ble_rf_tables_v15.h` e ajuste de VCO/registradores em `ble_radio.c`
  (funções `pa_set_cap`, `pa_set_fbds`, `pa_vco_stock_scan`, `pa_lut_w1` em
  `ble_radio.c:317-402`); o código é importado do stack e o estado BSS vive em `BLERAM`
  (`app.ld:19,38`).

## 6. Download mode, flashing e recuperação

### 6.1 Entrada no download mode (ROM/mask ROM)

- A mask ROM do AC791N lê a chave `USB_KEY = 0x16EF` no power-on; se presente, aborta o boot
  do flash e entra em **UBOOT1.00** (USB `4C4A:8057`, modo SCSI/disco, com `READ_MEMORY`)
  (`RECOVERY.md:18-25`; `tools/enter_download_mode.py:11-13,55`).
- **Dongle**: Seeed XIAO RP2040 rodando o firmware FM-1 Transporter (MIT) reconstruído com
  a janela de escrita do Pocket AMP: patch `pocket-amp-window.patch`; fio GP0=D+, GP1=D−,
  GND=GND, **VBUS não conectado**; unidade alimentada por bateria; 3 fios
  (`custom-fw/tools/transporter/README.md:1-18`; `pa_transporter.py:3-18`).
  `info` responde `OK key=980F type=3 id=856014 win=0-B5000` (janela `0x0–0xB5000` =
  MBR+uboot+app; recusa tudo ≥ `0xB5000`) (`transporter/README.md:8-13`; `pa_transporter.py:252-259`).
  Sessão UBOOT leva 13–35 s; tela fica preta; `PULSE: D+ high` → `VID=4C4A PID=8057` →
  `UBOOT READY` (`RECOVERY.md:79-86`).
- **Outras VID/PID**: stock V1.05 enumera `3654:7756`; V1.03 `4C4A:C755`;
  `4D4A:4155` é o loader OTA JieLi (espera imagem por USB MIDI; não serve para dump)
  (`enter_download_mode.py:55-57,225-228`; `RECOVERY.md:132-135`).
- **Comando "enter upgrade"**: `F0 22 24 35 7F F7` enviado por USB-MIDI com a unidade
  rodando leva à reset para o download mode; a variante `F0 22 24 35 7D F7` (verificada no
  FM-1) faz a unidade sair do bus ~21 ms e voltar como `4C4A:8057` ~1 s depois
  (`enter_download_mode.py:20-24,53-54`). No firmware Onyx, o frame `0x7F`/`0x7D` é
  reconhecido por `check_ota_special_sysex` (`usb_ble.c:285-296`).
- **Combo físico**: HOME+PARA pressionados por 2 s chamam `rc_recover_uboot()`, com marcador
  `0x52455343` em `0x01C7C3F0` (`audio_alnk.c:239-240`). O self-rescue de 5 s faz o mesmo
  (`main.c:471-483`).

### 6.2 Ferramentas de flash/recuperação

- **`pa_transporter.py`** (`tools/pa_transporter.py:1-647`): subcomandos
  `ports`, `wait`, `info`, `dump`, `drill`, `break`, `flash`, `crash`, `blackbox`, `runapp`
  (`:21-26`). `dump` lê `DEFAULT_LEN=0x100000` duas vezes, compara e salva `dump1.bin`,
  `dump2.bin`, `manifest.json` com SHA-256 (`:45,197-231`). `drill` só grava a partir de uma
  baseline confirmada no ledger (`qa/hw_ledger.json`), com erase/write/read-back/compare
  por setor, retries, `--repair`, `--full-verify`, e `break` apaga um setor de app apenas
  com `--i-understand` (para testar recuperação) (`:261-363`). `flash` exige backup no
  ledger e recusa imagem incompatível com a janela do Transporter (`:402-470`).
- **`jl_safe_flash.py`** (`tools/jl_safe_flash.py`): regras de segurança (cabeçalho `:12-34`):
  1. IDENTITY: `CHIP_KEY=0x980F` e flash ID devem bater com o ledger (`:17,68,250-272`);
  2. PROTECTED: boot head `0x000000–0x004000`, `key_mac` (último setor `0xFF000`), BTIF
     `0x0BD000`, USER `0x0BE000` (`:19-24,72-78,100-101`); `USER_STORE 0x86000–0xB4000`
     protegida em escrita custom (`:79`);
  3. `IMAGE_WINDOW = (0x4000,0x86000)` para imagem custom, porém `restore` do stock usa
     `(0x4000,0xB5000)` (`:80,362`; `:5-8` no cabeçalho);
  4. operações por setor; cada setor é verificado; falha faz retry até 3 vezes e aborta
     (`RETRIES=3`, `:74,413-415`);
  5. journal e resume: grava `qa/reports/flash_journal_<timestamp>.json` e reexecutar o
     mesmo comando retoma setores já corretos (`:32,353-381,402,496-514`);
  6. consentimento: dry-run por padrão; `--write` exige digitar `WRITE`
     (`:34,384-440,519-525`).
  Modos `write` e `restore` (+ `--from-dump`, `--stock-fwsc`, `--ref`) (`:40-42,541-560`).
- **`flash_unit.py`** (`tools/flash_unit.py:1-21,59-170`): workflow numerado:
  0 `--enter-download-mode` envia o frame "enter upgrade" ao firmware rodando via USB-MIDI;
  1 identifica o chip; 2 dump duplo/referência; 3 dry-run (planeja setores); 4 `WRITE`
  digitado; 5 read-back do chip inteiro contra a imagem esperada. Detecta imagem custom vs
  stock e para o stock pergunta duas vezes (pois o app stock é maior e apaga capturas/cabines
  armazenadas) (`:19,80-170`).
- **`enter_download_mode.py`** (experimental): lista portas/dispositivos, `--query` lê a
  identidade via OTA query, `--enter --i-understand` envia `F0 22 24 35 7F/7D F7` (seletor
  `--frame`), opcionalmente chama `jl-uboot-tool` para leitura (`enter_download_mode.py:1-33,53-54,159-254`).
- **`jl_ram_read.py`**: leitura somente-leitura via `READ_MEMORY` do estágio ROM
  (`UBOOT1.00`, SCSI/admin), chunks ≤512 B (`CHUNK=256`), lê black box `0x01C7C000`, crash
  record `0x01C7C300`, USB debug `0x01C7C3C0`, bench/audio stats `0x01C7C250`
  (`custom-fw/tools/jl_ram_read.py`; `hw_test.py:10-13`; `audio_alnk.c:67-72`).
- **OTA pelo próprio firmware** (sem dongle): `ota_host_pc.py` + editor web; o unit puxa a
  imagem via comandos `0x30` do firmware `pa_ota_session` (nada é escrito pelo host; o host
  só responde reads) (`ota_host_pc.py:1-44`; `Onyx_Web_Editor.html:134-140`).
- **`qa/reports` e ledger**: `custom-fw/qa/hw_ledger.json`, `baseline.json` guardam o hash do
  dump baseline e janela do Transporter (`pa_transporter.py:276,341`; `jl_safe_flash.py:65-67`).
- **Ordem prática** (`RECOVERY.md:67-145`): backup do dump de 1 MB duas vezes e verificação;
  restaurar stock com `drill ... 0x4000-0xB5000 --repair --full-verify` (176 setores);
  recuperar unidade morta via dongle; restaurar boot area só em emergência com `--boot-area`;
  validar depois que a unidade enumera como `3654:7756`.

## 7. Emulador desktop e WASM

- **Filosofia** (comum aos dois): não é um reimplementação — é o firmware real (DSP, NAM,
  FX, SYS, UI, input) com **somente a camada de board substituída** (`custom-fw/emu/README.md:1-12`;
  `custom-fw/wasm/pa_wasm.c:1-12`). A fonte de verdade dos módulos é o manifesto
  `custom-fw/sources.txt`: grupos `g_dsp/g_nam/g_fx/g_sys/g_board`; alvos `[device]` (tudo),
  `[emu]` (exclui `main.c`, `audio_alnk.c`, `st7735s.c`, `smp_cpu1.c`, `ota_hw.c`), `[wasm]`
  (exclui além disso `spi_nor.c`, `gpio_scan.c`, `usb_ble.c`) (`sources.txt:25-60`;
  `tools/check_sources.py` falha se entrada obsoleta ou módulo órfão, `sources.txt:8-18`;
  `build.ps1:96-102`).
- **Emulador nativo** (`custom-fw/emu/emu_bridge.c`): DLL nativa com 36 exports; entry
  `emu_init()` inicializa adaptador, SysEx, BLE, etc. (`emu_bridge.c:216-258`); áudio entra por
  `emu_process_audio_f32` em blocos `PA_BLOCK_N` e chama `pa_audio_core_process_half` +
  tick (`emu_bridge.c:305-365,487-499`); o callback de áudio é o **relógio** do firmware
  (`s_emu_us/s_emu_ms`, `emu_bridge.c:40-53,641-678`). `emu_process_audio_f32` aceita
  entrada mono float e saída L/R float (`:487`); o caminho tem "adapter" para
  `nframes % 64 != 0` (`:448-499`).
- **API de UI/gestos** (o firmware decide click no *release*): `emu_ui_tap(mask,hold_ms)`,
  `emu_ui_press`, `emu_ui_release` (contato < 20 ms é esticado para 60 ms),
  `emu_ui_enc(delta)`, `emu_ui_pot(q12)`, `emu_ui_input` legado
  (`emu/emu_bridge.c:561-787`; `emu/README.md:34-80`). No firmware: VOL−/VOL+/`<`/`>`
  disparam na borda de pressão com repetição 350 ms; PARA e HOME disparam click no release;
  hold PARA 1 s = Save, 2 s = Move; HOME 1,5 s = Stomp Lock (`emu/README.md:22-33`).
  O pot MASTER tem taper −40..0 dB; volume do preset linear 0..100 (`emu/README.md`; `emu_bridge.c`).
- **HTTP server** (`custom-fw/emu/server.py`, thread HTTP em `:8080`): rotas `GET`
  `/api/state`, `/api/lcd`, `/api/telemetry`, `/api/devices`, `/api/onyx_screens`,
  `/api/stock_assets`; `POST /api/input` (gestos), `/api/sysex` (alimenta
  `emu_feed_sysex_bytes`), `/api/load_nam`, `/api/load_ir`, `/api/load_sample_nam`,
  `/api/ble_midi` (via `emu_feed_ble_midi`) (`emu/server.py:808-1095`; `emu_http` em
  `emu_bridge.c:154-158`). O áudio usa sounddevice/ASIO com fallback `[Safe Offline]
  Simulation Only` (`emu/README.md:10-15`; `server.py:425-470,618`).
- **WASM** (`custom-fw/wasm/pa_wasm.c`, `build_wasm.py`, `serve.py`): compilado com `zig cc
  -target wasm32` (`build_wasm.py:1-12`); lista de fontes lida de `sources.txt` `[wasm]`
  (`build_wasm.py:20-50`). Shims: framebuffer LCD 240×240 RGB565, setters de botões/encoder,
  flash simulada de 1 MB em memória salvável, pool DSP real de 147.456 B (erro "out of
  SRAM" igual ao device), relógio ms controlado pelo host (`pa_wasm.c:1-25,46-75,141-208,257-411`).
  Exports notáveis: `pa_wasm_lcd_ptr/w/h`, `pa_wasm_press/release`, `pa_wasm_pool_used/size`,
  `pa_wasm_flash_ptr/size`, `pa_wasm_preset_*`, `pa_wasm_nam_count`, `pa_wasm_add_nam`
  (`pa_wasm.c:46-410`). `serve.py` serve em `127.0.0.1:8099` (com COOP/COEP para
  SharedArrayBuffer) (`wasm/serve.py:1-45`). Workbench em `wasm/workbench.html`; testes JS
  `wasm/test_*.js`, `groove_render.js`.
- **Testes host**: `Makefile:94-152` compila dezenas de suítes C (`test_reclaim`, `test_dsp_chain`,
  `test_full_firmware`, `test_robustness`, `test_sysex_read`, `test_ble_midi`,
  `test_wavenet_fast` etc.) com `PA_HOST_SIM=1`. `emu/test_*.py` cobre gestos e UI; `test/*.c`
  cobre o núcleo com shims host. `build.ps1:100-240` também roda suítes Windows (clock ms,
  OTA, robustez, remap de canais BLE, emulação do kernel WaveNet).

## 8. Build e empacotamento

- **Makefile** (`custom-fw/Makefile`): `BOARD ?= pocket_amp` (`:8`; erro para outro board,
  `:12-13`); `BLE ?= 0` (`:9`); flags host `-O2 -Wall -Wextra -Iinclude -DPA_HOST_SIM=1
  -DBOARD_POCKET_AMP=1` (`:19`); toolchain JieLi `PI32_CC/LD/OC` em
  `$(HOME)/tools/jieli/C$/JL/pi32` (Windows) ou `/opt/jieli/...` via `JIELI_ROOT` (`:22-38`);
  `PI32_CFLAGS = -target pi32v2 -mcpu=r3 -O2 -ffreestanding -fno-builtin -isystem ... -Iinclude
  -Isrc/board/ble_platform -Ithird_party/optimist_ble/src -Ithird_party/optimist_ble/hal`
  (`:40`). Alvos: `all` = `test`, `cross` (compila cada fonte sem linkar), `fw`
  (`:140-148`): compila, linka com `app.ld` (`-lc -lm -lcompiler_rt`), extrai `.text` →
  `app.bin` e chama `pack_ufw.py --template-fwsc "../../Pocket AMP.fwsc"`.
- **`build.ps1`** (Windows, script mestre): flags `-Ble` (`PA_BLE=1`), validação com
  `Invoke-Checked`, apaga `build_pi32` a cada execução e remove imagens velhas
  (`build.ps1:8-9,43-48,52,80-85`); checa `sources.txt` (`:96-102`); compila suítes host e
  cross (`:121-240`); gera nome de release `Onyx_1.19` a partir de contador de build
  (`:249-271`); compila startup e módulos (`:288-315`), linka e extrai seções `.text`,
  `.data`, `.ram_text`, `.ramfn`, `.c1_text`, `.flashfn` (`:318-339`), confere tamanho
  contra `0x81CD9` (`:369`), compila DLL do emulador (`:376`), loader Onyx (`:387`), baixa
  SDK (`:388`), gera pacote `onyx_pkg_make.py ... --product ("Pocket AMP_{0}" -f $packNum)`
  (`:393-396`), empacota `.ufw/.fwsc/area` via `pack_ufw.py` (`:400-404`) e valida com
  `test_onyx_package.py` (`:396`).
- **`get_sdk_files.py`**: baixa os três arquivos SDK Apache-2.0 do repositório JieLi AC79
  (URL Gitee em commit fixo) e verifica SHA-256 fixado; saída em
  `custom-fw/third_party/jieli_sdk_files` (`get_sdk_files.py`; `build.ps1:388`).
- **`check_flash_sanity.py`**: sanity check de imagens de flash (tamanho, fill, MBR
  `0x0000–0x0120`, app area) (`tools/check_flash_sanity.py`).
- **`sources.txt`** é o único lugar que decide quais módulos cada alvo compila; o
  `build.ps1` e o `build_wasm.py` o leem; `check_sources.py` valida (ver §7).
- **Licenciamento**: firmware GPL-3.0-only; stack BLE `GPL-3.0-only OR MPL-2.0` + tabela
  `Apache-2.0`; SPL SDK `Apache-2.0`; release inclui `NOTICE.md` e `LICENSES/`
  (`README.md`; `optimist_ble/README.md:5-6`; `onyx_pkg_make.py:14-15`; `release/Onyx_1.19/SHA256SUMS`).

## 9. Compatibilidade com firmware de fábrica

- **O que o custom preserva**: todas as regiões do stock fora da janela RW (`0xB5000` VM log,
  BTIF, USER, bundle `0xBF000`, presets salvos `0xFB000`, `save1` `0xFF000`, boot head)
  nunca são escritas pelo firmware custom (`pa_flash_map.h:6-8,12-31`). Logo um rollback para
  o `.fwsc` original restaura o stock sem perda de calibração, desde que o flash tool
  respeite as mesmas proteções (`pa_flash_map.h:7-8`; `jl_safe_flash.py:19-24`;
  `RECOVERY.md:60-65`). O firmware custom também **lê** o bundle de fábrica em `0xBF000` e
  espelha os trims BLE do log stock `0xB5000` para `0x88D00` (`pa_flash_map.h:26,65,97-98`).
- **Comandos stock respondidos** (`MIDI-MAP-CUSTOM.md:116-130`; `sysex.c:339-484`):
  `1/17/18/21/23/24/25/34/35/48` **e** as famílias novas `80..84` (mais o canal `7D` e OTA).
  Sem handler/documentação interna: `2,3,4,11,12,13,16` e `26,30` (`pa_protocol.h:18-25`;
  `MIDI-MAP-CUSTOM.md:332-345`). A query OTA `F0 00 32 45 ...` e identidade
  `"Pocket AMP_105"` são respondidas tanto no stock quanto no Onyx (o editor usa isso para
  distinguir Onyx vs stock/loader) (`Onyx_Web_Editor.html:405-434`;
  `pa_ota_session.c:15-18`).
- **Compatibilidade de banco de presets**: leitura do banco stock de 80×92 B + trailer
  `PATCHEND`; bytes livres mapeados para `PA-EXT v1`; trailer aceita último byte `0` ou `E`
  (D7); efeitos stock mapeados para os slots Onyx (`MIDI-MAP-CUSTOM.md:157-219,332-345`).
- **Achados de incompatibilidade/gaps documentados** (`MIDI-MAP-CUSTOM.md:332-345`):
  - **D1** (corrigido): integridade/CRC do upload NAM; hoje `commit_upload_session` valida
    magic/tamanho/CRC (`sysex.c:197-327`);
  - **D2**: record de estado (cmd 23/21/35) e bloco de 16 B (cmd 24) são constantes
    (`0,0,0,0,50,100,0,0` e bloco fixo) — `sysex.c:151-170,400-470`;
  - **D3**: `WRITE_BEGIN` só com `u24` de comprimento assume target NAM (`sysex.c:342-372`);
    por isso upload de preset/banco pelo caminho stock não funciona sem target explícito;
  - **D4/D5**: MOD do stock tem Tremolo 2/Flanger 3; no firmware Onyx estão trocados —
    afeta presets 25 e 28; importer copia índice-a-índice (suspeito) (`MIDI-MAP-CUSTOM.md:253-265`);
  - **D6**: DLY panel "Dual" com p3 = grit;
  - **D7**: trailer `PATCHEND` último byte 0x00 (stock) vs 0x45 `E` (app) (`:169,343`);
  - **D8**: FX type 4 existe em bancos custom do app (slot 5 em uso; FX slots 4,5 não são
    livres) (`:186,233,343`);
  - **D9**: `Level` (MASTER) não copiado no import (`MIDI-MAP-CUSTOM.md:332-345`).
- **Diferenças de layout**: o custom usa `0x86000–0xB3FFF` para loja própria (46 setores),
  não usada pelo stock; o app stock tem 723 KB e ocupa até ~`0xB4B93`, enquanto o app Onyx
  cabe antes de `0x86000` (`pa_flash_map.h:13-20`; `pack_ufw.py:26-30`; `app.ld:5-10`).
  Um restore stock (`jl_safe_flash.py restore`/`drill 0x4000-0xB5000 --repair`) sobrescreve
  `0x86000–0xB4FFF` e por isso apaga capturas/cabines do usuário — o tool avisa e pede
  dupla confirmação (`jl_safe_flash.py:79,310-337`; `flash_unit.py:19`).
- **Boot area e SPL**: o loader Onyx não escreve o head (`onyx_pkg_make.py:7-8`;
  `pa_ota_session.c:17`), então um update Onyx mantém MBR/uboot/isd_config originais; o
  caminho de volta stock do PC reescreve o app area (e opcionalmente boot area com
  `--boot-area` no dongle) (`RECOVERY.md:56,122-130`; `pa_transporter.py:410-470`).

## 10. Constantes, magics e tabelas notáveis

| Constante | Valor | Onde |
|---|---|---|
| Chip key AC791N | `0x980F` | `jl_app_area.py:36`; `pack_ufw.py:23`; `onyx_pkg_make.py:31` |
| JEDEC flash | `0x856014` (P25Q80, 1 MB) | `pa_flash_map.h:4`; `RECOVERY.md:49` |
| SFC XOR poly / init | `0x1021` / `0xFFFF` | `pack_ufw.py:51-71`; `jl_app_area.py:49,63-70` |
| CRC16 | CCITT/XMODEM init 0 | `jl_app_area.py:53-56`; `pack_ufw.py:57-63` |
| App area base / app.bin | `0x4000` / `+0x120` | `jl_app_area.py:37-40`; `pa_flash_map.h:50-53` |
| App slot máx | `0x81CD9` (531.673 B) | `pack_ufw.py:28-29` |
| FWSC target | `"Pocket AMP_105"` | `pack_ufw.py:30` |
| FWSC marcador fim | `0x7D`, 20 bytes a cada 47 | `pack_ufw.py:90-116` |
| Preset magic | `"PMP2"` = `0x32504D50` | `mvave_device.py:73`; `sysex.c:197+` |
| NAM GRU tag | `LMT` = `0x00544D4C` em `+0x183C/+0x1EBC` | `pack_nam_am3.py:27` |
| Struct NAM | `0xFC8` (4.040 B), Q21 `2^21-1` | `pack_nam_am3.py:23-26` |
| Cabinete ref L2 | `400150.0` Q18; taps 1024; `2^18` | `pa_import.py:42-43`; `pack_nam_am3.py:24` |
| SysEx header | `00 59`, cmd, len u24le, payload, `~sum` | `pa_protocol.h:9-12` |
| SysEx max payload | 256 B | `pa_sysex.h:28` |
| Upload buffer | 8192 (dev) / 32768 (host) | `pa_sysex.h:49-53` |
| USB VID:PID / bcdDevice | `0x1209:0x0001` / `0x0101` | `pa_usb_desc.h:24-33` |
| USB áudio maxp | 294 B; EP3 IN/OUT | `pa_usb_desc.h:24,54,61` |
| OTA magic reboot | `0xA5` | `pa_usb_ble.h:26-27` |
| OTA ident / loader | `Pocket AMP_105` / `ota-Pocket AMP_105` / `ONYX-LOADER-0001` | `pa_ota_session.c:15-17` |
| OTA staging | `0xB8000–0xBCFFF`; record `0xBCF00` | `pa_ota_session.h:23-26` |
| OTA record magics | `0x5A0D`, `0x5A01`, `0x5441` em +2/+4/+6 | `pa_ota_session.c:393-395` |
| UBOOT USB_KEY | `0x16EF`; UBOOT `4C4A:8057`; stock `3654:7756` | `RECOVERY.md:21-22`; `enter_download_mode.py:55-57` |
| BLE addr salt | `"PocketAMP-BLE-addr-v1"` | `ble_radio.c:132-139` |
| BLE name / adv | `"Onyx_BLE"`; 400×0.625 ms = 250 ms | `ble_radio.c:52-55` |
| BLE status magic | `"BLE1"` `0x31454C42`; prev `"PREV"` `0x56455250` | `ble_radio.c:168,457,473` |
| BLE ptr magic | `"BLEP"` `0x50454C42` em `0x01C7D5D0` | `ble_radio.c:241-251`; `pa_ble_radio.h:32` |
| BLE diag magics | `ble_dg` `"BLEL"`; bloco `BLDG` `0x47444C42` (2456 B); layout 2380 B | `pa_ble_diag.h:26`; `ble_diag_decode.py:14-18`; `ble_diag_layout.json` |
| BLE-MIDI UUIDs | svc `03B80E5A-…`, char `7772E5DB-…`, CCCD `0x0073` | `MIDI-MAP-CUSTOM.md:27` |
| Diag 7D | `01/81` flash, `02/82` RAM, `03/83` perfil; cap 256 B; falha `len=0xFFFF` | `pa_diag.h:18-34` |
| RAM read range | `0x01C00000–0x01C7FFFF` | `pa_diag.h:32-33` |
| Timer4 / relógio | `0x00010800`, 24 MHz, ratio ×15, wrap 49 dias | `pa_hw.h:124`; `main.c:421-454` |
| CPU freq assumida | 360 MHz (datasheet 320) | `pa_config.h:13-21` |
| Pool DSP | 147.456 B | `pa_config.h:42-49` |
| Watchdog clear key | `0x5A`, `JL_WDT_BASE=0xFFFFFFFF` | `pa_hw.h:147-149` |
| Self-rescue | 5 s até `rc_recover_uboot` | `main.c:471-483` |
| App area RAM/Flash | `_ustack_top=0x01C7A000`, `_sstack_top=0x01C7C000`, guard `0x01C74000` | `app.ld:42-43` |
| Pacotes 1.19 | `.bin` 324.956 B; `.fwsc` 685.381 B | `docs/firmware/`; `release/Onyx_1.19/SHA256SUMS` |
| Trailer stock | `PATCHEND` + 2 B (último 0x00 ou 0x45) | `MIDI-MAP-CUSTOM.md:169` |
| Bundle fábrica | `0xBF000`, `0x3C000` (20×8K + 20×4K) | `pa_flash_map.h:64-65` |
| Preset bank | 80×184 B + 16 B header = 14.736 B por banco | `pa_flash_map.h:83-86` |
| Shared sector | settings 2 KB, NAM reg 1,5 KB, trims 256 B, bond 512 B (8×64) | `pa_flash_map.h:88-101` |
| SysEx diag IIO | `0x7D` manufacturer ID | `pa_diag.h:18` |

## 11. O que é reutilizável / portável

- **Portável com pouco esforço** (camada de plataforma isolada):
  - pipeline de build e empacotamento: `pack_ufw.py`, `jl_app_area.py`, `lz4blk.py`,
    `onyx_pkg_make.py`, `build_full_flash_image.py`, `verify_package.py` — assumem AC791N
    (`0x980F`) e flash 1 MB; para outro chip/SoC é preciso mudar `CHIP_KEY`, tamanho e mapa
    (`pack_ufw.py:23-30`; `pa_flash_map.h:42-44` já bloqueia `BOARD_BLACKBOX`).
  - cliente SysEx `mvave_device.py` (protocolo documentado, checksum e packing) e
    `ble_diag_decode.py` (layout); o parser/dispatcher C em `sysex.c` é reutilizável em
    qualquer transporte que entregue bytes do frame `F0..F7` (USB, BLE via `ble_midi.c`,
    emulador via sink `pa_sysex_set_reply_sink`) (`sysex.c:68-75`; `pa_sysex.h:97-109`).
  - `ble_midi.c` (framing BLE-MIDI 1.0) e o decoder/encoder Python de `mvave_device.py` são
    padrão e independentes do hardware.
  - `emu_bridge.c`/`emu/server.py` e `wasm/pa_wasm.c` mostram o padrão de portar o firmware
    para host/browser apenas trocando a board layer via `sources.txt` (`sources.txt:25-60`;
    `wasm/pa_wasm.c:1-12`); o próprio README de `board_blackbox.h` documenta o contrato de
    macros de board (`include/boards/board_blackbox.h:8-9`).
- **Específico do dispositivo** (exige engenharia reversa/validação própria):
  - layout de flash (`pa_flash_map.h`), mapa de pinos (`board_pocket_amp.h`), registradores
    de periféricos (USB, SFC, ALNK, P33/WDT, acelerador), sequência de boot/CRT0 e
    configuração do linker (`app.ld`), trims de rádio BLE (`ble_radio.c:105-139`), janela do
    dongle (`transporter/README.md:8-13`) e constantes de OTA/loader (`pa_ota_session.c:15-18`).
  - O editor web (`web/Onyx_Web_Editor.html`) é fortemente acoplado aos comandos `80..84`,
    `7D` e OTA; serve como referência completa de implementação JS de packing/8→7, backup de
    regiões críticas e import `.abkx` (`:469-756`).
- **Padrões reaproveitáveis de segurança**: `jl_safe_flash.py` (IDENTITY/PROTECTED/ledger/
  journal/dry-run/typed WRITE) e `pa_transporter.py` (dump duplo comparado, drill com
  baseline, break só para teste) são um modelo de flashing seguro para qualquer dispositivo
  com download mode.

## 12. Lacunas e incertezas

- **Frequência real da CPU**: 360 MHz é suposição; datasheet 320 MHz; percentuais de carga
  podem estar ~11 % otimistas (`pa_config.h:13-21`). Não há medição publicada no repo (o
  código tem `pa_alu_loop` para medir, `entry.S:187-203`).
- **CFG/DSP_PARAM_SET etc. stock**: comandos `2,3,4,11,12,13,16,26,30` sem handler
  documentado; formato dos payloads e semântica exata desconhecidos (`pa_protocol.h:16-35`;
  `MIDI-MAP-CUSTOM.md:120-130`).
- **`PA-EXT` (`0x40..0x48`)**: proposto em `MIDI-MAP-CUSTOM.md:131-150`; **não** há
  despacho correspondente no `sysex.c` atual (dispatcher cobre só cmd 1..84 listados em
  `pa_protocol.h:16-35`, `sysex.c:339-484`). Não confundir proposta com implementação.
- **D2/records constantes**: cmd 23/21/35 retornam record de 8 B fixo e cmd 24 bloco de
  16 B fixo (`sysex.c:151-170,400-470`); o protocolo stock real provavelmente devolve estado
  vivo — comportamento do editor stock com o firmware Onyx não é totalmente validado.
- **Limite de escrita do loader**: comentário cita `[0x4000, 0xA5000)` versus app area
  real `[0x4000, 0x86000)` (custom) e `[0x4000, 0xB4FFF]` (stock) — ver §4.5 **[D]**;
  não foi achado o código exato do loader (`loader/onyx_loader.c`) que fecha essa conta.
- **Layouts duplicados de diag BLE**: `ble_diag_layout.json` (2380 B, `ble_dg` do stack) e
  `pa_ble_diag.h`/`ble_diag_decode.py` (2456 B, `"BLDG"`, 256 eventos ×8 B) coexistem; o
  trabalho de campo deve confirmar qual bloco cada endereço aponta (ponteiro em
  `PA_BLE_PTR_ADDR[2]`/`[4]`, `pa_ble_radio.h:30-32`).
- **Board ST7789 vs ST7735S**: `board_pocket_amp.h:3` diz ST7789; `app.ld:3` e código
  histórico citam ST7735S; o driver real `st7735s.c` usa a inicialização de ST7735S — **[D]**
  confirmar o controlador físico antes de portar (diferenças de MADCTL/init).
- **Divergência de nome do app/versão**: `PA_FW_VERSION=119` mostrado como "1.19"
  (`pa_config.h:37-39`); OS pkg usa `Pocket AMP_<nnn>` (ex.: `Pocket AMP_105` para stock
  V1.05) — o sufixo numérico do produto no `.fwsc` é versão de pacote, não do firmware
  (`pack_ufw.py:30`; `onyx_pkg_make.py:18`).
- **BUG/limitação conhecida de `check_flash_sanity`/scripts**: não foram executados neste
  relatório; validações de layout foram feitas por leitura de código. Não há garantia de que
  todos os caminhos de `flash_unit.py --enter-download-mode` funcionem em todas as revisões
  do firmware stock (o próprio `enter_download_mode.py` se declara experimental,
  `:20-29`).
- **Acesso ao hardware**: tudo aqui é derivado de leitura estática dos fontes e docs do
  repo; nenhum comando de flash, dump ou escrita foi executado durante esta análise
  (conforme a restrição de somente leitura).
