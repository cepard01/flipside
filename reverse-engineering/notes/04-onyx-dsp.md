# Onyx — Motor de áudio, efeitos, NAM, Groove Station, UI e estado

Relatório de engenharia reversa (somente leitura) do firmware open-source **Onyx** para o
pedal M-VAVE **Pocket Onyx** (SoC JieLi AC791N / WL82, `pi32v2`). Repo analisado:
`/home/cepos/Desktop/pocketonyx` (nenhum arquivo do repo foi modificado). Escopo: DSP,
NAM, FX, grafo de áudio, Groove Station, afinador, presets/settings, segundo núcleo, UI e
QA/bench. Hardware, boot, flash, USB/SysEx/BLE e recuperação estão no relatório
`03-onyx-platform.md`; aqui o foco é o áudio e o que o controla.

Legenda: **[F]** fato documentado no código/ferramenta; **[I]** inferência derivada de
evidências parciais; **[D]** discrepância, comentário legado ou ambiguidade detectada.
Citações usam caminhos relativos à raiz do repo e linhas no formato `caminho:linha`.

Constantes globais usadas em todo o texto: taxa de amostragem nativa **44.100 Hz**
(`custom-fw/include/pa_config.h:11-12`), bloco de **64 amostras** por canal
(`custom-fw/include/pa_config.h:22`) = **1,451 ms**; aritmética principal em **Q21**
(`PA_Q21_ONE = 1<<21 = 2 097 152 = 1.0`, `custom-fw/include/pa_model.h:24-28`);
amostra PCM em `int32_t` Q21 com fundo de escala ~`±2^21` (com headroom; ver §11).

## 1. Motor de áudio e grafo de 8 slots

- **Cadeia de processamento por bloco (`pa_audio_core_process_half`)** [F]: a ISR de áudio
  entrega `rx_half`/`tx_half` (64 amostras por canal) e o motor é chamado com o estado
  global `s_chain`/`s_ui`/`s_drums`/`s_usb` (`custom-fw/src/sys/pa_audio_core.c:1127-1145,1208-1271`).
  O bloco somado é processado por `pa_audio_core_process_block` (`pa_audio_core.c:1338`),
  que orquestra: ganho de entrada → DC blocker de entrada → gate global → grafo FX →
  filtro de fizz pós-AMP → soft-ceiling/limiter → volume mestre → DC blocker de saída →
  dither/quantização; há também suporte a rota/balanceamento estéreo
  (`pa_audio_core.c:350-389,1481`).
- **Ordem padrão dos 8 slots** [F]: `slot_order = {DYN, DRIVE, AMP, CAB, EQ, MOD, DLY, REV}`
  (rigidamente essa ordem por padrão, mas reordenável por `slot_order[0..7]`;
  `custom-fw/src/fx/fx_graph.c:160-167`; enum em `custom-fw/include/pa_fx.h`). O grafo é
  `pa_fx_chain_t` com até 8 `fx_node_t`, flags `active`/`tail_draining`, parâmetros em
  shadow para bypass e replay (`fx_graph.c:287-351`, `pa_fx.h:104-118`).
- **Contagem atual de tipos por slot** [F]: `DYN=5`, `DRIVE=6`, `MOD=7`, `EQ=3`, `DLY=9`,
  `REV=7` (`custom-fw/src/fx/fx_graph.c:318-325`). `AMBIENCE` foi removido do REV na
  1.13 e os índices remapeados para `ROOM` (`fx_graph.c:325`). **[D]** comentários legados
  em `custom-fw/include/pa_fx.h:44-49` ainda falam em 5 delays/6 reverbs (e EQ de 3
  bandas) e `custom-fw/test/EFFECT_MATRIX.md` menciona 4 dinâmicas/5 delays/6 reverbs; o
  código/UI atuais são a fonte de verdade (5/6/7/3/9/7).
- **Modo mono/estéreo e split** [F]: com `stereo_split` o bloco é processado em L/R até
  o CAB; o CAB soma L+R antes de entregar mono, e blocos estéreo posteriores (MOD/DLY/REV)
  recebem o sinal somado (`fx_graph.c:691-700`, `test/EFFECT_MATRIX.md`). O estado
  `g_pa_cab_stereo` controla o caminho estéreo do CAB (`fx_graph.c:901`).
- **Gate global e fizz pós-AMP** [F]: existe gate global com histerese de 6 dB
  (`fx_graph.c:541`); o filtro de fizz roda após o AMP com 3 níveis (6,5 / 5 / 4 kHz),
  biquads Q21 de 2 estágios por canal com coeficientes tabelados
  (`k_fizz_coef[3][2][5]`, `fx_graph.c:502-516`; níveis em `fx_graph.c:499-507`). No
  segundo núcleo o fizz roda no core 0 sobre o bloco entregue (`fx_graph.c:646-648,939-941`).
- **Filtro de amostras selvagens** [F]: amostras acima de 64×FS são filtradas/limitadas
  antes de entrar no grafo (`PA_WILD_Q21 = 134217728 = 64.0`,
  `custom-fw/include/pa_wild.h:15`; aplicação em `fx_graph.c:384-385`).
- **Limiter/ceiling** [F]: o soft ceiling tem joelho em `knee = 1869214` (≈0,891×ONE, taxa
  4:1) e teto `ONE-1`; há brickwall e modos `PA_LMT_MODE_*` (brickwall default,
  `fx_graph.c:121`, `pa_audio_core.c:1329-1332`). O limiter opera em sub-blocos de 16
  amostras (`fx_graph.c:422-438`). O modo é configurável por `pa_fx_chain_set_output_limit_mode`
  (`fx_graph.c:373`).
- **DC blockers** [F]: entrada `dc_r = 2092558` (≈0,9978 em Q21, `fx_graph.c:793`);
  saída `dc_r = 2086663` (≈0,995 em Q21, `pa_audio_core.c:1481`). O estado do DC blocker de
  saída é reiniciado/zera em reset de modelo (`pa_audio_core.c:1192`).
- **Volume mestre** [F]: lei de taper do potenciômetro/`out_level_pct`: `dB = -40 + 0,4*pct`,
  de -40 dB (0 %) a 0 dB (100 %), convertida para Q15 (`pa_audio_core.c:350-389`). O pot
  físico é lido por SARADC de 12 bits → % com histerese de 2 % (`pa_audio_core.c`; ver §9).
- **Crossfade e swap** [F]: troca de preset/modelo faz fade-out/fade-in com ganho Q21 por
  amostra, `PA_XF_BLOCKS = 12` → 12×64 = **768 amostras = 17,4 ms**
  (`pa_audio_core.c:308-309,315-345`). Após o swap há settle de **24 blocos (≈35 ms)**
  (`pa_audio_core.c`; ver também §2/§8) e warm-up de saída de `PA_DC_HOLD_SAMPLES = 448`
  amostras (7 blocos, ~10 ms) com ganho 0 enquanto o DC blocker rastreia
  (`custom-fw/include/pa_model.h:21-22`, `pa_audio_core.c:338-339`). O boot silencia
  **207 blocos** e depois aplica rampa de subida (512/512 Q15 ≈ 93 ms)
  (`pa_audio_core.c:1162-1164`).
- **Overload popup** [F]: a regra é 1,5 s de janela / 250 ms de sustentação para exibir,
  3 s de exibição e 8 s de cooldown (`pa_audio_core.c:733-750`). Medidores de nível
  cobrem -45..0 dBFS (`pa_audio_core.c:392-393`).
- **Persistência de settings** [F]: após 5 s sem mudanças (e no máximo um save a cada 8 s)
  o estado da UI é gravado; cada save quiesce o áudio (mute, interrupções off, segundo
  núcleo parado), e a cada 32º save reescreve o setor inteiro de 4 KB
  (`pa_audio_core.c:37-38`, `pa_audio_core.c:820-850`).
- **Bloco de entrada/roteamento** [F]: `pa_audio_core_set_routing(route, balance)` aceita
  `route 0..4` e `balance -50..+50`; ganhos L/R calculados por 0,02/ passo
  (`pa_audio_core.c:358-369`). `pa_audio_core_route_block` aplica a matriz
  (`pa_audio_core.c:371+`).
- **Nó AMP** [F]: tone stack de 4 bandas + trim de modelo. Bandas padrão: 300 Hz (-8..+8 dB),
  2000 Hz (-8..+8 dB), 4000 Hz (-8..+8 dB), 5000 Hz (-6..+6 dB); tipos RBJ
  `{0,1,2,1}` (shelf/peak/shelf/shelf), Q `{0.707,0.7,0.707,0.9}`; GAIN -15..+15 dB;
  MASTER = 2×knob (`pa_audio_core.c:77-145`). Os 20 amps de fábrica têm trims de saída
  `k_amp_out_trim_db[20]` (ex.: slot 2 = +24 dB, slot 7 = -8 dB, `pa_audio_core.c:88-93`).
  Capturas NAM do usuário usam voicing genérico 300/2000/4000 Hz e trim 0
  (`pa_audio_core.c:88-145`).
- **Fila de efeitos / snapshot** [F]: parâmetros da UI chegam ao motor por
  `pa_fx_chain_set_param` com conversão Q16↔Q21 e replay de shadow em bypass
  (`fx_graph.c:287-351`); o snapshot de estado para SysEx/editor está em
  `pa_ui_state_snapshot` (`ui_app.c` ~2537).

## 2. Catálogo de efeitos

Todos os parâmetros de usuário chegam como **0..100** (ou Q16/Q21 no motor); as leis de
mapeamento abaixo vêm dos comentários/código de cada módulo. Onde a conversão exata não
foi achada no código, a faixa é citada e a linearidade é marcada **[I]**.

### 2.1 Dinâmica — 5 modelos (slot DYN)

- **Tipos** [F]: 0 `GATE_PLUS` ("GATE"), 1 `BOOST` ("BOOST+GATE"), 2 `COMPRESS`
  ("COMP+GATE"), 3 `AI_GATE_MS` ("AI GATE MS"), 4 `COMP` ("COMP")
  (`custom-fw/src/fx/fx_dynamics.c:40-47`; tabela UI em `ui_app.c:210-320`).
- **Parâmetros (ids)** [F]: 0 TYPE, 1 GATE threshold/intensidade, 2 DECAY
  (sustain/release), 3 ATTACK, 4 LEVEL, 5 BIAS (AI floor), 6 RANGE (piso -60..-6 dB/expansor,
  0 = mute total), 7 MAKEUP manual (-12..+24 dB), 8 AUTO_MAKEUP (`fx_dynamics.c:49-58`).
- **Gate** [F]: detector passa-altas de 2ª ordem em 50 Hz → `|x|` → seguidor de pico com
  ataque instantâneo e release de 25 ms; abre em THRESH, fecha 6 dB abaixo após hold de
  50 ms; ganho exatamente 1.0 quando aberto, fades exponenciais; knobs: RATIO = release
  20 ms..1 s, ATTACK = 0,1..5 ms, LEVEL 0..1 (100 % = unity). AI GATE MS rastreia o piso
  de ruído enquanto fechado e abre com margem `Bias` (`fx_dynamics.c:14-34`).
- **Compressor** [F]: atualizado a cada 8 amostras; detector é máximo móvel de
  **11,6..23 ms** (duas janelas de 512 amostras); no domínio dB, razão real
  **1:1..20:1** via `20^knob`, joelho suave de 6 dB; ataque 0,5..30 ms (a 90 %); release
  `80 ms + 12×attack` (a 90 %, após o hold do detector); makeup automático mantém pico de
  -15 dBFS (-18 dBFS RMS), limitado a +20 dB; LEVEL 0..1 (100 % = unity). Em COMP+GATE o
  threshold é -30 dBFS e o knob 0 é do gate; em COMP o threshold vai de -50..-10 dBFS
  (`fx_dynamics.c:35-38`).
- **Custo** [F]: `14000` ciclos/modelo no orçamento (`pa_dsp_cost.h:22`) ou 45 µs medidos
  (`fx_graph.c:873`).

### 2.2 Drive — 6 modelos (slot DRIVE)

- **Tipos** [F]: `TS-808`, `KLON`, `OCD`, `RAT`, `BIG MUFF`, `FUZZ FACE`
  (`custom-fw/src/fx/fx_drive.c:40-90`; UI `ui_app.c:210-320`).
- **Parâmetros** [F]: GRIT, TONE, LEVEL e TYPE (id 3) (`fx_drive.c:1-90`).
- **Tabela de modelo** [F] (`k_models`, `fx_drive.c:40-90`): HP/LP de entrada-saída e faixa
  de ganho: TS-808 720 Hz/6000 Hz, 6..120×; KLON 160 Hz/8000 Hz, 1,5..60×; OCD
  160 Hz/6500 Hz, 3..150×; RAT 120 Hz/4500 Hz, 2..400×; BIG MUFF 100 Hz/3400 Hz,
  15..600×; FUZZ FACE 80 Hz/7000 Hz, 4..150×. O knob GRIT mapeia a faixa de ganho e TONE
  o corte/realce (mapeamento 0..100 provavelmente linear/log — **[I]** para a curva exata).
- **Processamento** [F]: sobreamostragem 4× com HIIR (dois estágios 2× allpass
  half-band, `fx_drive.c:47-56`, `custom-fw/src/dsp/pa_oversample.h:6-9`); fallback 2×
  `g_pa_drive_os2` sob governador de CPU; clipper com anti-derivative antialiasing
  (ADAA de 1ª ordem) (`fx_drive.c:61-90`); tabela `k_match_db[6][5]` iguala loudness entre
  modelos (`fx_drive.c:78-90`).

### 2.3 EQ — 3 modelos (slot EQ)

- **Tipos** [F]: 0 `5-BAND`, 1 `LOW/HIGH CUT`, 2 `PARAMETRIC-3` (`fx_graph.c:323`,
  `ui_app.c:210-320`).
- **5-BAND** [F]: 5 bandas peaking em **100/400/1k/3k/8k Hz**, Q 1,2, ±12 dB cada
  (`custom-fw/src/fx/fx_eq.c:56-68`). Coeficientes `k_band_cos_w0`/`k_band_alpha`
  pré-calculados.
- **LOW/HIGH CUT** [F]: passa-altas Butterworth 24 dB/oitava **20..500 Hz**, passa-baixas
  **2..20 kHz** e LEVEL ±12 dB (`fx_eq.c:1-45`).
- **PARAMETRIC-3** [F]: low shelf 120 Hz, mid peaking Q 1,0 com frequência 200 Hz..5 kHz,
  high shelf 4 kHz, todas ±12 dB (`fx_eq.c:1-45`).
- **Implementação** [F]: biquads DF2T em Q21 com coeficientes em buffers ping-pong e
  estado em float (`fx_eq.c:1-45`); custo 15000 ciclos (`pa_dsp_cost.h:26`) ou 190 µs
  (`fx_graph.c:873`).

### 2.4 Modulação — 7 modelos (slot MOD)

- **Tipos** [F]: 0 CHORUS, 1 PHASER, 2 FLANGER, 3 TREMOLO, 4 VIBRATO, 5 WAH, 6 AUTO WAH
  (`custom-fw/src/fx/fx_mod.c:1-50`; UI `ui_app.c:210-320`).
- **Parâmetros** [F]: 0 RATE, 1 DEPTH, 2 MIX, 3 FDBK (ressonância nos WAH), 10 = tipo
  (`fx_mod.c:15-16`).
- **RATE 0..100 → Hz** [F]: incremento de fase por amostra
  `inc = 9739 + (val * 779134 >> 21)` (2^32 = um ciclo), cobrindo **0,10..8,10 Hz**
  (`fx_mod.c:75-86`); `pa_mod_rate_mhz()` converte para mili-Hz na tela.
- **Algoritmos** [F] (`fx_mod.c:1-50,88-130`):
  - CHORUS: dois taps modulados 15/16 ms ±5 ms, L/R em quadratura.
  - PHASER: 4 estágios allpass por lado, varredura 200 Hz..2 kHz (faixa Phase 90).
  - FLANGER: 1..6,8 ms com feedback (sem through-zero).
  - TREMOLO/VIBRATO: LFO triangular dobrado `(3t - t^3)/2`.
  - WAH: band-pass ressonante varrido pelo LFO, 380 Hz..2,2 kHz.
  - AUTO WAH: filtro segue o sinal (ataque 3 ms, release 150 ms, -42..-6 dBFS).
  - Interpolação de tap cúbica de 4 pontos (Hermite); linha de atraso de **1024 floats**,
    preenchida com 1024 amostras no warm-up; MIX equal-power (cos/sin); allpass com
    `ap_coef` (`fx_mod.c:88-130`).
- **Custo** [F]: 22000 ciclos (`pa_dsp_cost.h:27`) ou 75 µs (`fx_graph.c:873`).

### 2.5 Delay — 9 modelos (slot DLY)

- **Tipos** [F]: `ANALOG`, `DUCK`, `DTAPE`, `DUAL`, `LOFI`, `DIGITAL`, `PINGPONG`,
  `REVERSE`, `SLAPBACK` (`custom-fw/src/fx/fx_delay.c:48-127`; UI `ui_app.c:210-320`).
- **Parâmetros** [F]: 0 TYPE, 1 FB, 2 MIX, 3 TIME, 4 AUX, 5 SPEED, 6 DEPTH, 7 TAIL
  (`fx_delay.c:48-127`).
- **Buffer/tempo** [F]: linha de **32768 `int16_t` (64 KB)**, máximo 32767 amostras =
  **743 ms** a 44,1 kHz (`fx_delay.c`; ver também §11). O tempo por tipo é obtido por
  `pa_dly_time_ms`; a variação de TIME usa glide Q8 (`DLY_GLIDE_Q8 = 32`) e saltos
  >2048 amostras fazem crossfade de **2048 amostras (≈46 ms)** (`fx_delay.c:48-127`).
  Calculadora/leitura de tempo fica em `pa_dly_time_ms` (`pa_fx.h`).
- **Custo** [F]: 24000 ciclos (`pa_dsp_cost.h:28`) ou 85 µs (`fx_graph.c:873`).

### 2.6 Reverb — 7 modelos (slot REV)

- **Tipos** [F]: 0 ROOM, 1 HALL, 2 SWELL, 3 SPRING, 4 SHIMMER, 5 CLOUD, 6 PLATE;
  `REV_TYPE_AMBIENCE=7` foi removido da UI (índices remapeados para ROOM,
  `custom-fw/src/fx/fx_reverb.c:1-101`, `fx_graph.c:325`, `ui_app.c:210-320`).
- **Tank** [F]: tanque de **12 648 `int32_t` Q21 = 50 592 B**; 4 combs de 2200 amostras,
  3 allpass de 600 e shimmer de 2048 no offset 10 600 (`fx_reverb.c:74-101`). Modo
  `PA_REV_CLASSIC_FLOAT 1` usa caminho float clássico para o tank (`fx_reverb.c:1-101`).
- **Decaimento/RT60** [F]: `RT60 = (3 / |log10 g|) × D / 44100` s, onde D é o período do
  comb (`fx_reverb.c:62-65`). Tabelas de combs/allpass são congeladas (trocar o slot exige
  editar `k_*_combs/k_*_ap_lens`). Limiares: `REV_SHIM_LOOP_MAX = 1782579` (0,85),
  `REV_DC_POLE = 2086666` (0,995), `REV_MOD_MAX = 8` (`fx_reverb.c:74-101`).
- **Modelos por tipo** [F] (`fx_reverb.c:8-18`): SWELL = envelope de pedal de volume
  (Decay, Mix, HPass, LPass, RiseTime); SPRING = 1..4 molas ativas (Combs); SHIMMER =
  Decay, Mix, Tone, Pitch 0..+2 oitavas, Amount; PLATE = difusores de entrada + tank
  allpass "figura-8" em dois ramos, decay 0,5..6 s; ROOM/HALL/CLOUD usuais; AMBIENCE
  removido tinha 10 taps por lado em 8..80 ms (`fx_reverb.c:1-101`).
- **Custo** [F]: 52000 ciclos (`pa_dsp_cost.h:29`) ou 270 µs (`fx_graph.c:873`).

## 3. NAM (Neural Amp Modeler)

- **Formato suportado** [F]: o firmware embarcado só implementa **A2-Lite** (23 camadas,
  **1 871 pesos**, 5 voicings) — A2-Full (8 canais, 12 146 pesos) estourou a POOL e foi
  removido (`custom-fw/include/pa_wavenet.h:5-30,34-35`). Há tabela de especificações por
  camada `g_pa_wn_specs` (`custom-fw/src/nam/pa_wavenet.c:20-44`).
- **Memória A2-Lite** [F]: pesos 1 871 floats = 7 484 B + ring buffer de 19 062 floats =
  76 248 B → **83 732 B** (comentário de header; `pa_wavenet.h:24-35`). Há variantes
  float e Q21 por bloco, além de variantes fast/asm (`pa_wavenet.c`).
- **GRU A2** [F]: 16 unidades ocultas, 1 entrada, Q21; **PA_NAM_FLOAT 1** usa o GRU em
  float por padrão (`custom-fw/src/nam/nam_engine.c:68-69`; dims em
  `custom-fw/include/pa_config.h:53-54`, `pa_model.h:24-28`). Blob serializado tem
  **3 852 B** (`PA_NAM_BLOB_BYTES`); formato empacotado `0xFC8` = **4 040 B**:
  `W_z` em 0x000, `W_r` em 0x440, `W_n` em 0x880, bias/head em 0xC80, work/dc_bias em
  0xDC0, com magic LMT `0x00544D4C` e calibração de 44 100 passos com entrada zero
  (`custom-fw/tools/pack_nam_am3.py`; `custom-fw/include/pa_model.h:30-70`).
- **Layout do runtime GRU** [F] (`custom-fw/include/pa_model.h:30-70`): `w_r_hw[9][17]` +
  `w_r_cpu[7][17]` + `w_z_hw[9][17]` + `w_z_cpu[7][17]` + `w_n_hw[9][16]` +
  `w_n_cpu[7][16]` + `w_in[16]` + `w_out[16]` + `r_gate[16]` + `z_gate[16]` +
  `n_rec[16]` + `h_state[16]` + `x_in_q21` + biases + `b_out` = 3 852 B; 9 linhas
  rodam no acelerador HW (0x01EE0400) e 7 no CPU (`PA_NAM_HW_ROWS=9`, `CPU_ROWS=7`,
  `pa_model.h:17-19`).
- **Híbrido HW/CPU e auto-tune** [F]: acelerador em `0x01EE0400` recebe MATMAC/GRU; há
  fallback para CPU em timeout de READY (`custom-fw/src/dsp/hw_accel.c`,
  `custom-fw/include/pa_hw_accel.h`). O escalonador híbrido ajusta linhas CPU entre 9..13
  automaticamente após 6 000 blocos / conforme carga (`nam_engine.c:60-220`). Há ainda
  guarda de NaN/estado e calibração de zero-input (`nam_engine.c`).
- **Filtros pós-NAM** [F]: de-fizz `k_alpha_defizz = 1345532/2097152` (≈0,6417) e DC
  blocker `k_dc_r = 2095697/2097152` (≈0,9993), com hold de `PA_DC_HOLD_SAMPLES = 448`
  amostras após reset (`nam_engine.c:178,641`; `pa_model.h:21-22`; pós-filtros descritos
  em `pa_wavenet.h:116-128`).
- **Carregamento/validação** [F]: `pa_user_nam_load_into_dsp` aceita container **WAVE**,
  blob cru ou GRU de 3 852 B com CRC; makeup `10^(makeup_db_x4/80)`; WaveNet só aceita
  1 871/1 870 pesos; rejeita valores não finitos; `input_trim` default 1.0
  (`custom-fw/src/nam/pa_wavenet.c:131-165`). Default unit 0 (`nam_engine.c`).
- **Armazenamento de usuário** [F] (`custom-fw/include/pa_user_nam.h`,
  `custom-fw/src/sys/pa_user_nam.c`): 20 entradas lógicas (0..19 de fábrica, 20..39
  usuário); 15 slots físicos de 8 KB (0xBB000 + 14 no user store a partir de 0x88000);
  blob máx. 8192 no device / 32768 no host; registro de metadados com magic **"NAM4"**
  (`0x4E414D34`), versões V3/V2 migradas, campos active/type/voicing/has_cab/blob_slot/
  blob_len/blob_crc32/head_scale/input_trim/name[24]/amp_knobs[6] (neutro 50)/
  makeup_db_x4/flags (bit0 ≈ GRU, bit7 embedded 0x80). Registro em setores A/B com
  seq+CRC, adição transacional com rollback, `-5` = cheio, load muta o AMP, confere CRC,
  parseia WAVE/raw/3852 e desliga o CAB se `has_cab`.
- **Dados stock** [F]: registros AM3/AM4 na partição de fábrica 0xBF000 (8 KB por amp) e
  cabs em `base+0x28000` (`custom-fw/src/sys/stock_assets.c`; `include/pa_stock_assets.h`).
- **Custo** [F]: 135 000 ciclos/modelo (`pa_dsp_cost.h:24`) ou 1 210 µs medidos
  (`fx_graph.c:873`) — o slot mais caro.

## 4. CAB e convolução

- **Caminho ativo** [F]: `PA_CAB_FFT 1` (default) usa **convolução particionada em float
  via FFT no CPU** (`custom-fw/src/fx/fx_cab_ir.c:23-30`, `fft_conv.c`), pois o FIR do
  acelerador escrevia 129 palavras para um bloco de 64 amostras e lia Q18 como se fossem 64
  (`fx_cab_ir.c:23-27`). O caminho HW/Q18 antigo (`!PA_CAB_FFT`) está desativado, com
  `CAB_PART_LEN=64` e `CAB_MAX_PARTS=PA_IR_MAX_TAPS/64` (`fx_cab_ir.c:32-33`;
  `PA_IR_MAX_TAPS=2048`, `pa_config.h:58`).
- **FFT/partição** [F]: partições de **64 amostras**; padrão **16 partições** → **1024
  taps**; FFT de 64 pontos radix-4 / 128 real split (`fft_conv.c`); `fc_mac` com
  acumuladores duplos em ordem bin-outer; rampa de crossfade de 24 blocos; custo de
  referência **1 153 ciclos/amostra** para 1024 taps (`fft_conv.c`; `bench/README.md`).
- **Parâmetros** [F]: LEVEL, LOWCUT, HICUT (3 knobs; `ui_app.c` tabela de parâmetros do
  CAB) com filtros de corte aplicados na IR/sinal (`fx_cab_ir.c`).
- **Cabs de fábrica** [F]: **20 cabs stock** (`PA_STOCK_CAB_COUNT`); IRs AM3/AM4 na
  partição de fábrica 0xBF000; base dos cabs `+0x28000` (4 KB); **1024 taps** em 24 bits
  deslocados `>>5` para Q18; fade raised-cosine de **64 taps**; fallback sintético de
  **512 taps** se não houver IR (`custom-fw/src/sys/stock_assets.c`,
  `include/pa_stock_assets.h`). A contagem lógica de cabs é `pa_cab_total_count()` =
  stock + cabs de usuário/embutidos (`ui_app.c:180-199`).
- **Cabs do usuário** [F] (`custom-fw/include/pa_user_cab.h`, `pa_user_cab.c`):
  **15 slots × 4 KB**; IR de **16..1024 taps em Q18**; magic **"CAB1"** (`0x43414231`);
  struct de slot 24 B; registro de **372 B** em setores alternados com seq+CRC; códigos
  de retorno -1..-6; blob gravado antes do registro; CRC conferido no load; delete apaga
  o registro primeiro e depois o blob; suporte a rename/clear. O stock + imagem + slots
  formam a numeração lógica (`ui_app.c:180-199`).
- **Integração com presets/NAM** [F]: cabs por slot têm `has_cab`/type; quando a captura
  NAM traz cab embutido, o CAB do grafo é desligado (`pa_user_nam.c`; `pa_user_nam.h`);
  o modo AMP_RETURN força `force_cab_off = 1` para não brigar com o preset
  (`fx_graph.c:370`).
- **Custo** [F]: 38000 ciclos no modelo (`pa_dsp_cost.h:25`) ou 340 µs medidos
  (`fx_graph.c:873`).

## 5. Groove Station (bateria procedural e metrônomo)

- **Motor** [F]: `drums_synth.c` roda a **22,05 kHz** (metade de 44,1 kHz) com **13 vozes**
  (`KICK, SNARE, RIM, HAT, PEDAL, OPEN, CRASH, RIDE, BELL, TOM_LO, TOM_MID, TOM_HI,
  CLICK`) e tabela de trims `k_voice` (`custom-fw/src/dsp/drums_synth.c:47-61`;
  `custom-fw/include/pa_drums.h`). A velocidade usa tabela de 16 entradas Q15 com lei de
  potência 1,5 (`drums_synth.c:66-69`).
- **Tempo/estrutura** [F]: `step_len = (220500 << 16) / bpm` (passo de 16avos a 22,05 kHz),
  BPM **40..240**; **49 estilos** = **40 grooves + 9 metrônomo** (`pa_drums.h:29-38`),
  **48 passos por compasso**, máximo **384 passos** (8 compassos); `drums_synth.c:117-118`.
  A UI redesenhada só expõe os grooves (9 estilos METRO ficaram inalcançáveis; não há
  mais clique separado, `pa_audio_core.c:796-804`).
- **Limiter/volume** [F]: teto `DRUM_LIM_CEIL = 0,89125 × 2^21` (**-1 dBFS**), release
  `0,99102`, lookahead de **36 amostras a 22,05 kHz** (≈1,63 ms); o header cita 72
  amostras a 44,1 kHz / 1,6 ms (**[D]** mesma grandeza temporal em unidades trocadas);
  nível 100 % = **-3 dB** (`pa_drums.h:92-96,140`). A voz CLICK/metrônomo é PCM16
  (`custom-fw/src/dsp/drum_codec.h:5-23`).
- **Codecs** [F] (`drum_codec.h`): PCM16 para clique; **IMA-ADPCM4** com tabela de passos
  de 89 entradas, tabela de índices, nibble baixo primeiro; **G.711 µ-law** para vozes.
  Síntese de KICK (seno com queda de pitch, envelope em dois estágios, ruído LPF e tanh
  racional) e TOM (seno + sobretom 0,25 em 1,58× + ruído HP2/LP) (`drum_codec.h:38-126`).
- **Geração de kit/patterns** [F]: `tools/gen_drum_kit.py` gera 12 vozes + clique
  normalizadas a pico **29000** (`gen_drum_kit.py`); `tools/gen_drum_patterns.py` usa grade
  de 16avos = **3 passos** do motor, quiálteras = **4 passos**; velocidades `X=120`,
  `x=100`, `o=80`, `g=44`; lanes `K S R H P O C Y B L M T`, 3 vozes por groove
  (`gen_drum_patterns.py`). Debug em SRAM `0x01C7D540` (`drums_synth.c`).
- **Integração/UI** [F]: a UI controla BPM/estilo/volume/playing via `pa_drums_set_*`;
  o playhead mostra o passo que está soando (`pa_drums_sounding_step`,
  `pa_audio_core.c:806-816`); abrir o afinador pausa a bateria e retoma ao fechar
  (`pa_audio_core.c:784-788`). Transporte grande na view DRUMS (`ui_app.c:1378-1411`).
  O estado é persistido em `pa_settings_t` (bpm/pattern/volume/on; `pa_settings.h:10-66`).

## 6. Afinador (YIN)

- **Algoritmo** [F]: YIN com decimação **4** (`TUNER_DEC=4`, média de 4 amostras e
  `>>8` para int16), janela **512**, tau **11..190** → **1 002 Hz..58 Hz** (com
  `f = (44100/4)/tau`), limiar **0,15** (`custom-fw/src/dsp/tuner.c:22-30,176,
  222-226`). O sinal é acumulado em ring de **1024** (`PA_TUNER_RING`,
  `include/pa_ui.h:55-85`).
- **Gate/hold/histerese** [F]: gate de **500 Q21** (≈-72 dBFS); hold de **2 756 blocos =
  4 s**; histerese de **62 cents** para trocar a nota; interpolação parabólica do mínimo
  de YIN; referência **430..450 Hz**, default **440**; bypass volume default **100**
  (`tuner.c:37-38,69-74,176`). Parâmetros de UI `TUNER_SLICE=12`, `TUNER_NEED=702`
  (`tuner.c:26-27`; `custom-fw/include/pa_ui.h:53`).
- **Suavização e UI** [F]: `pa_tuner_ui_tick` suaviza 1/4 por tick quando |cents| < 10
  (`tuner.c:258-268`); a tela redesenha no máximo a ~30 Hz quando nota/oitava/cents
  mudam (`pa_audio_core.c:773-782`); nota em x=120, verde ±3 cents, âmbar ±15, cinza em
  held, 7 pontos de medidor de entrada (`ui_app.c`, render do afinador). O bypass aplica
  `bypass_volume` no sinal (0 = mute, 100 = dry unity) (`tuner.c:205-230`).
- **Custo/estado** [F]: `pa_tuner_state_t` em `pa_ui.h:55-85`; o afinador roda no core 0
  (não há slot de custo fixo em `pa_dsp_cost.h`; **[I]** pequeno frente ao total).

## 7. Presets, settings e `.abkx`

- **Banco de presets** [F] (`custom-fw/include/pa_preset.h:17-85`, `src/sys/preset.c`):
  **80 presets** = 40 de fábrica (P01..P40) + 40 do usuário; registro **v2 de 164 B**,
  magic **"PMP2"** (`0x32504D50`), v1 **"PAMP"** (`0x50414D50`) migrado no boot; banco =
  16 + 80×164 = **13 136 B**, cabe no setor de 16 KB. Cada preset guarda nome, gênero,
  volume, amp, cab, mask, 6 parâmetros Q16 por slot, `slot_enable/order/type`,
  `stomp_map[4]` e CRC32 (polinômio `0xEDB88320`); há helpers Q16↔Q21. A UI converte
  0..100 para Q16 com `(pct*65535+50)/100` (`tools/abkx_to_json.py`).
- **Presets de fábrica** [F]: `custom-fw/src/sys/factory_presets.inc` (137 linhas, 40
  entradas `pa_factory_t` com `name, genre, vol, amp, cab, mask, set, type[8][6]`;
  `factory_presets.inc:1-20`).
- **Settings** [F] (`custom-fw/include/pa_settings.h:10-66`, `src/sys/settings.c`):
  magic **"PSET"** (`0x54455350`), v1, tamanho/seq, campos `last_preset`, `home_view`,
  `play_mode`, `fizz_level`, `display`, `out_level_pct`, `io`, taxa USB/BT/mute do
  tuner/ref, BPM/pattern/vol/on da bateria, modo do limiter, `usb_loopback`, EQ global,
  `stereo_width`, `route`, `usb_mode` e CRC32. Defaults + log de slots de 64 B (32 no
  setor compartilhado de 2 KB; até 64); gravação por seq+CRC; setor compartilhado de
  4 KB é reescrito a cada 32 saves. Persistência: quiet 5 s, gap mínimo 8 s
  (`pa_audio_core.c:37-38`).
- **Conversão `.abkx` (editor stock)** [F] (`custom-fw/tools/abkx_to_json.py`): banco
  stock de **80 × 92 B + trailer de 10 B = 7 370 B**; mapeamento de slots
  `FX/AMP/MOD/DLY/REV/CAB → DYN/AMP/MOD/DLY/REV/CAB`; bloco **PA-EXT de 13 bytes** para
  DRIVE/EQ/presença/trim/tipo; defaults neutros; remapeamentos MOD `{2:3,3:2}`, DLY
  `ext→5..8`, REV `ext→PLATE 6`, `AMBIENCE→0`; `stomp_map` default
  `{DRIVE, MOD, DLY, REV}`.
- **SysEx/editor** [F] (`custom-fw/include/pa_sysex.h`, `src/sys/sysex.c`): F0..F7 com
  packing 8→7 bits; frame interno `00 59 <cmd> <len:u24le> <payload> ~sum&0xFF`; payload
  máx. **256**; `SX_PACK_MAX=384`; alvos de upload `PRESET 0 / NAM 1 / CAB 2 /
  SETTINGS 3 / PRESET_RESTORE 4`; staging **8192 device / 32768 host**
  (`pa_sysex.h:48-57`); comandos write begin 25 / chunk 34 / commit 48; device info 1/17;
  descriptor 18 (`PD01` rev1 record 8 block 16); leitura record/block; `PA_STATE` 128 B
  com offsets fixos (`pa_sysex.h:67-95`); `PA_FLASH` read 128 B; `PA_PRESET` 164 B;
  `PA_NAMES`; `PA_USER` delete/rename/clear; drain; read 35. Slots especiais 0xFE (cab
  live RAM) e 0xFF (primeiro livre p/ NAM/CAB); upload ao vivo recusado com swap pendente;
  ack `[rx_bytes u24, state]`.
- **Fábrica/usuário** [F]: 40 presets de fábrica também podem ser restaurados via alvo
  `PRESET_RESTORE`; NAM/CAB de usuário usam os stores descritos em §3/§4; o banco de
  presets nunca referencia blob NAM/CAB diretamente, só o índice/tipo (o type index é a
  chave; entradas deletadas deixam buracos no numbering, `ui_app.c:180-199`).

## 8. CPU, orçamento e segundo núcleo

- **Relógio e orçamento** [F]: `PA_CPU_HZ = 360 000 000` é **suposição** (o datasheet do
  AC791N indica 320 MHz; a conversão do Timer4 usa 24 MHz × 15; `custom-fw/include/pa_config.h:13-21`).
  Orçamento por bloco: `360e6 × 64 / 44100 = 522 448 ciclos` (`pa_dsp_cost.h:10`),
  ou **8 163 ciclos/amostra**; em 320 MHz seriam 464 399 ciclos/bloco. O Timer4 a 24 MHz
  dá 1 451 µs = 34 824 ticks por bloco; o modelo usa **34 800 ticks** para o core 1
  (`smp_cpu1.c`).
- **Custos por slot** [F]: modelo `pa_dsp_slot_cycles[8] = {14000, 18500, 135000, 38000,
  15000, 22000, 24000, 52000}` (DYN, DRV, AMP, CAB, EQ, MOD, DLY, REV; soma 318 500
  ciclos ≈ 61 % do bloco; `pa_dsp_cost.h:22-30`). **Medidos** `k_slot_cost_us[8] =
  {45, 330, 1210, 340, 190, 75, 85, 270}` µs/bloco (`fx_graph.c:872-873`; soma 2 545 µs
  > 1 451 µs do bloco). **[D]** as duas tabelas não são conversões coerentes entre si
  (ex.: AMP 135 000 ciclos a 360 MHz = 375 µs, mas 1 210 µs medido); a tabela em µs serve
  ao balanceamento do core 1, não ao orçamento total.
- **Segundo núcleo (core 1)** [F]: `PA_FEAT_SMP_CPU1 = 0` por padrão — desligado até
  verificação em hardware físico (`pa_config.h:64`). O código existe: core 1 habilitado
  por `JL_CPU1_CTRL` `0x01EEE004` bit3 (enable) / bit1 (hold), entrada em
  `0x01C7FFF8` (stub em flash), mesma clock de 329 MHz (`custom-fw/src/board/cpu1.c:7-12,34-38`,
  `src/sys/smp_cpu1.c`). O hook `pa_fx_chain_run_stereo` entrega o **front** (condicionamento
  + slots até o AMP) ao core 1 e devolve a saída do AMP do bloco anterior; core 0 roda os
  slots pós-AMP e o tail, com **+1 bloco de latência**; se o core 1 perder o prazo, cai
  para o core 0 (`fx_graph.c:900-941`; `pa_fx.h:154-156`). Status em SRAM
  `0x01C7D200` ("SMPS") e probe de swap `0x01C7D240` ("SWPD") (`smp_cpu1.c:13-24`).
- **SMP detalhes** [F]: orçamento do core 1 = **34 800 ticks TIMER4/bloco** (24 MHz,
  1,45 ms); primeiros 4 jobs esperam 12 ms e depois 1,2 ms; bloco atrasado é silenciado e
  o job é aguardado de novo; `SMP_LATE_MAX=64`; stack markers; espera máx. 100 ms; botão
  de boot desabilita o core 1; carga em permille com EMA `>>4`; check word
  `fn ^ arg ^ (job * 0x9E3779B1)` (`smp_cpu1.c`). O recorte do core 1 é escolhido por
  `choose_core1_lo`: começa com `30 µs + custo do AMP` e adiciona slots anteriores enquanto
  couber no orçamento default **1 300 µs** (`fx_graph.c:874-888`; `pa_fx.h:154-156`).
- **Governador de CPU / proteção** [F]: `pa_fx_chain_set_core1_budget_us` ajusta o
  orçamento; o drive cai de 4× para 2× sob pressão (`g_pa_drive_os2`); o governador da ISR
  desliga o processamento estéreo e reduz partições do CAB em níveis após picos
  (`audio_alnk.c:128-208`). O `g_pa_audio.bypass` entra após **8 blocos consecutivos**
  acima do orçamento da ISR (`audio_alnk.c:154-162`).
- **Orçamento da ISR** [F]: `PA_ISR_BUDGET_CYC = 1440 × 24` ticks ≈ **1 440 µs** (margem de
  11 µs para 1 451 µs; o tripwire antigo de 1,35 ms causava auto-bypass com WaveNet+CAB+
  delay+reverb, `custom-fw/src/board/audio_alnk.c:73-75`). Acima de 8 blocos → bypass
  automático; há buffers ping-pong com `PA_ALNK_DMA_SLACK=8` de headroom
  (`audio_alnk.c:21-33`), IRQ 11 em `0x01C7FE2C`/`0x01EEF104`, e 3 interrupções no stop
  (`audio_alnk.c`). O `PA_AUDIO_EN_SETTLE_BLOCKS = 138` (≈200 ms) estabiliza o link antes
  de ligar o estágio (`audio_alnk.c:103`).
- **Medidor de CPU** [F] (`include/pa_cpu_meter.h`, `src/sys/cpu_meter.c`): 8 estágios
  (`NAM, EQ, DRIVE, DYN, DELAY, REVERB, MOD, MISC`), orçamento `cpu_hz*bloco/sr`, EMA
  com shift 3, pico em permille com decaimento lento; dependência de clock injetada para
  rodar em host (mesmo código no device e na simulação).
- **Event log** [F] (`include/pa_evlog.h`): 64 eventos de 16 B em `0x01C7D600`, header de
  16 B `{raw tick, code, a, b}`; códigos incluem BUTTONS, ENCODER, VIEW, PRESET, MODEL,
  SLOW_TICK, SWAP_REQ, SWAP_DONE, ISR_LONG, BYPASS, SMP, BOOT, RUNAWAY, AMP_RESET,
  GOVERNOR, AMP_SLOW, FREEZE, POOL_FAIL, LOAD_FAIL, BLE, MASTER; timing em SRAM
  `0x01C7D4E0`; overload `PA_XRUN_BURST=4`/`PA_XRUN_PER_SWAP=2` (`include/pa_overload.h`);
  profiler `DRVP` em `0x01C7E480` / `REVP` em `0x01C7E4C0` (`include/pa_prof.h`).

## 9. UI e máquina de estados

- **Views** [F]: enum com **16 views** (`custom-fw/include/pa_ui.h:35-50`); a view
  `GLOBAL_EQ` (9) foi aposentada. Contexto `pa_ui_ctx_t` com defaults: preset_index 7
  (P08), preset_volume 85, master 100, home_view_mode 0, cursor em AMP, editor_cursor -1,
  selected_param 2 (`custom-fw/src/board/ui_app.c:2090-2180`).
- **Aparência** [F]: tema ONYX `{0x2945,0x528A,0x8C51}` e HIGH CONTRAST
  `{0x4A69,0x8410,0xC618}` (`ui_app.c:49-61`); `stereo_width` default 60, `usb_loopback`
  default 1, bateria BPM 120/estilo default, fizz enabled 1, tuner config. Display
  240×240 RGB565; home em grade 2×4 de tiles 50×58 em X{9,66,124,181} e Y{100,174}, com
  signal path, badge de preset, medidores, barra de master e lista (`ui_app.c`).
- **Bateria** [F]: ADC → %: `<528 → 0`, `>635 → 100`, senão `(adc*100 - 52646)/109`;
  0 → 255 sentinela (`ui_app.c:66-78`); mV→count com inclinação 5/33 (`ui_app.c:66-78`).
- **Editores** [F]: editores de bloco para os 8 slots; popup de volume; tela de tuner
  (nota em x=120, ±3/±15 cents, 7 pontos de entrada); Groove com transporte grande
  (`ui_app.c:1378-1411`).
- **Tabelas de modelo/parâmetros** [F] (`ui_app.c:210-320`): DYN `{GATE, BOOST+GATE,
  COMP+GATE, AI GATE MS, COMP}`, DRIVE 6, EQ `{5-BAND, LOW/HIGH CUT, PARAMETRIC-3}`, MOD
  `{CHORUS, PHASER, FLANGER, TREMOLO, VIBRATO, WAH, AUTO WAH}`, DLY `{ANALOG, DUCKING,
  TAPE, DUAL, LO-FI, DIGITAL, PING PONG, REVERSE, SLAPBACK}`, REV `{ROOM, HALL, SWELL,
  SPRING, SHIMMER, CLOUD, PLATE}`. Contagens de parâmetros: DYN 4, DRIVE 3, AMP 6, CAB 3,
  EQ 5-3-4, MOD 4, DLY 4, REV 4. Rótulos: AMP `GAIN/BASS/MID/TREBLE/PRES/MASTER`, CAB
  `LEVEL/LOWCUT/HICUT`, EQ bandas `100/400/1k/3k/8k`. Contagem de modelos é dinâmica
  (stock + usuário) via `get_slot_model_count` (`ui_app.c:180-199`). Sliders e widget de
  EQ em `ui_app.c:699`.
- **Settings na UI** [F]: linhas/valores incluem `FIZZ/OFF-LOW-MED-HIGH` (`ui_app.c:1621`),
  limiter `BRICK/SOFT/OFF`, USB `AMP/INTERFACE/IF+MONITOR`. `pa_ui_sync_from_preset`
  (`ui_app.c:2194`), `pa_ui_load_preset` (`:2210`), `pa_ui_apply_io_settings` (`:2242`),
  save/load (`~2342`).
- **MIDI** [F]: `pa_ui_midi_control` (`ui_app.c:2381-2494`) mapeia CCs incluindo preset,
  tuner, stomp, mover slots da cadeia (CC7), ref (CC16), bpm (CC1) e usb_loopback (CC18).
- **Snapshot** [F]: `pa_ui_state_snapshot` (`ui_app.c:~2537`) serializa o estado para o
  editor/SysEx (formato `PA_STATE` 128 B, `pa_sysex.h:67-95`).
- **Máquina de entrada** [F]: `pa_ui_handle_inputs` (`ui_app.c:2589-3490`): combos
  `TUNER` (VOL- + VOL+), `BANK` (`</>`), `DRUMS`; HOME com hold; navegação
  grade/banco/save/tuner/drums/settings/stomp/move/param edit; stomp play alterna
  `stomp_map[]`; a renderização é `pa_ui_render_pass` (`ui_app.c:3542`).
- **Render 5×7** [F] (`custom-fw/src/board/ui_5x7.c`): fonte 5×7 column-major ASCII
  0x20-0x5F (`ui_5x7.c:135-136`); tabela de glifos Onyx copiada para RAM
  (`ui_5x7.c:301-345`); band clipping/hash de 20 bandas × 12 linhas
  (`ui_5x7.c:13-26`); display-list com pool de 860 + 512 comandos de gap, strings de
  3 KB, stats em SRAM `0x01C7E740`, fallback por overflow e correções de glifo
  (`ui_5x7.c:34-75,206-215`); texto escalado com fallback (`ui_5x7.c:261-286`).

## 10. QA, bench e matriz de efeitos

- **Bench de DSP** [F] (`custom-fw/bench/README.md`): benchmark RAM-only em
  `0x01C02000`, medindo clock do core (soma dependente 64), FPU, WaveNet base/fast/fast6,
  biquads, CAB direto Q18 vs FFT float, GRU software, 6 drives e 7 mods; suporta
  `PA_HOST_SIM`; orçamento de referência 8 163 ciclos/amostra a 360 MHz (522 448/bloco);
  `--update-cost` grava o pior DRV/MOD por bloco, arredondado para 500 ciclos, em
  `include/pa_dsp_cost.h`.
- **Matriz de efeitos** [F] (`custom-fw/test/EFFECT_MATRIX.md`): `tools/stress_effects.py`
  usa a DLL do emulador via `pa_audio_core_process_half()`; aquecimento no terceiro terço;
  sinais seno 220 Hz -14/-6 dBFS, riff de rock e ruído DC; tabela de knobs default;
  testa efeitos isolados, todos os modelos, todos os pares (56 em ambas as ordens), cadeia
  inteira em 5 ordens e bypass; thresholds de sanidade e critérios de comportamento.
  Quatro falhas foram encontradas/corrigidas: EQ direito ausente, bypass perdendo
  settings, offset DC e EQ global da cadeia não inicializado. Amps high-gain metal
  cortam ~40 % do rail por design; nota: MOD/DLY/REV estéreo são somados pelo CAB.
  **[D]** contagens legadas (4 dinâmicas/5 delays/6 reverbs) desatualizadas.
- **Gate de QA** [F] (`custom-fw/tools/qa_gate.py`): veredictos `NO-GO` / `FLASH BLOCKED`
  / `READY FOR BENCH TEST` / `RELEASE GO`; estágios static/build/image/ledger; códigos
  HW-01..20, F-01..F-44+, U-01..U-25, S-xx, B-01, I-01..I-10, R-00..R-04, H-00/H-01;
  gera `qa/reports/qa-<stamp>.md` e `latest.md`.
- **Baseline** [F] (`custom-fw/qa/baseline.json`, atualizado 2026-11-05): `.text`
  362 776 B, `.ram_text` 0, `.c1_text` 48, `.data` 2 612, `.bss` 95 528, `.pool` 343 840;
  hash sha256 do fwsc stock `9584e81…`. Também há `qa/hw_ledger.json` (75 KB),
  `qa/spin_allowlist.txt` (299 B) e `qa/list_stomp_view.png`.
- **Emulador/WASM** [F]: `emu/emu_bridge.c` exporta a API de teste; `wasm/pa_wasm.c`
  exporta `pa_wasm_add_nam`, `pa_sysex_feed`, `pa_ui_render` etc. com flash simulada e
  testes (`wasm/test_jack.js` e correlatos).

## 11. Constantes, fórmulas e custos (resumo)

### 11.1 Números-chave

| Grandeza | Valor | Fonte |
|---|---|---|
| Taxa de amostragem | 44 100 Hz | `custom-fw/include/pa_config.h:11-12` |
| Bloco | 64 amostras = 1,451 ms | `pa_config.h:22` |
| Q21 unity | 2 097 152 | `pa_model.h:24-28` |
| Orçamento/bloco @360 MHz | 522 448 ciclos (8 163/amostra) | `pa_dsp_cost.h:10` |
| Orçamento ISR | 1 440 µs (34 560 ticks de 24 MHz) | `audio_alnk.c:75` |
| Orçamento core 1 | 34 800 ticks = 1 450 µs; recorte default 1 300 µs | `smp_cpu1.c`; `fx_graph.c:874` |
| Crossfade de swap | 12 blocos = 768 amostras = 17,4 ms | `pa_audio_core.c:308-309` |
| Warm-up pós-swap | 448 amostras (7 blocos ≈ 10 ms) | `pa_model.h:21-22` |
| Boot quiet | 207 blocos; rampa 512/512 Q15 ≈ 93 ms | `pa_audio_core.c:1162-1164` |
| Master taper | -40 + 0,4×pct dB (0..100 %) | `pa_audio_core.c:350-389` |
| Soft ceiling | knee 1 869 214; teto ONE-1; taxa 4:1 | `pa_audio_core.c:1329-1332` |
| DC blocker in/out | 2 092 558 / 2 086 663 (Q21) | `fx_graph.c:793`; `pa_audio_core.c:1481` |
| Wild sample | 64×FS = 134 217 728 Q21 | `pa_wild.h:15` |
| Fizz | 6,5/5/4 kHz, 2 estágios biquad Q21 | `fx_graph.c:499-516` |
| Pool DSP | 147 456 B | `pa_config.h:49` |
| IR máx. | 2 048 taps (default 1 024 / 16 partições) | `pa_config.h:58`; `fx_cab_ir.c:32-33` |
| Tank reverb | 12 648 int32 = 50 592 B | `fx_reverb.c:74-101` |
| Delay buffer | 32 768 int16 = 65 536 B (743 ms máx.) | `fx_delay.c` |
| A2-Lite | 1 871 pesos (7 484 B) + ring 76 248 B = 83 732 B | `pa_wavenet.h:24-35` |
| GRU A2 | 3 852 B runtime; blob empacotado 4 040 B | `pa_model.h:22,30-70`; `pack_nam_am3.py` |
| NAM user | 15 slots × 8 KB; blob device 8 192 / host 32 768 | `pa_user_nam.h`; `pa_user_nam.c` |
| CAB user | 15 slots × 4 KB; 16..1 024 taps Q18; reg. 372 B | `pa_user_cab.h` |
| Presets | 80 × 164 B + 16 = 13 136 B; 40+40 | `pa_preset.h:37-85` |
| Settings | setor 4 KB; log 64 B (32..64); quiet 5 s/gap 8 s | `pa_settings.h`; `pa_audio_core.c:37-38` |
| Tuner | dec 4, win 512, tau 11..190, 58..1 002 Hz | `tuner.c:22-30,176` |
| Drums | 22,05 kHz, 13 vozes, BPM 40..240, 48 passos/comp. | `drums_synth.c:47-61,117-118`; `pa_drums.h` |
| CPU clock | 360 MHz (suposição) vs 320 MHz (datasheet) | `pa_config.h:13-21` |

### 11.2 Mapeamentos 0–100 → unidades

| Parâmetro | Faixa / lei | Fonte |
|---|---|---|
| Master / out_level | -40..0 dB, `-40 + 0,4×pct` | `pa_audio_core.c:350-389` |
| MOD RATE | 0,10..8,10 Hz; `inc = 9739 + (val×779134 >> 21)` | `fx_mod.c:75-86` |
| MOD AUTO WAH detector | ataque 3 ms / release 150 ms; -42..-6 dBFS | `fx_mod.c:15-26` |
| DYN gate RATIO/release | 20 ms..1 s | `fx_dynamics.c:14-34` |
| DYN attack | 0,1..5 ms (gate) / 0,5..30 ms (compressor) | `fx_dynamics.c:14-38` |
| DYN compressor ratio | 1:1..20:1 via `20^knob` | `fx_dynamics.c:35-38` |
| DYN makeup | -12..+24 dB manual; auto até +20 dB | `fx_dynamics.c:49-58` |
| DYN threshold COMP | -50..-10 dBFS (-30 em COMP+GATE) | `fx_dynamics.c:35-38` |
| DRIVE gain | TS 6..120; KLON 1,5..60; OCD 3..150; RAT 2..400; MUFF 15..600; FACE 4..150 | `fx_drive.c:40-90` |
| DRIVE HP/LP | TS 720/6k; KLON 160/8k; OCD 160/6,5k; RAT 120/4,5k; MUFF 100/3,4k; FACE 80/7k | `fx_drive.c:40-90` |
| EQ 5-band | 100/400/1k/3k/8k Hz, Q 1,2, ±12 dB | `fx_eq.c:56-68` |
| EQ cut | HP 20..500 Hz; LP 2..20 kHz; 24 dB/oit.; LEVEL ±12 dB | `fx_eq.c:1-45` |
| EQ param-3 | low 120 Hz; mid 200..5 000 Hz Q 1; high 4 kHz; ±12 dB | `fx_eq.c:1-45` |
| DLY time | 1..32767 amostras (743 ms máx.) | `fx_delay.c` |
| DLY jump | >2 048 amostras → crossfade 2 048 (46 ms); glide Q8 32 | `fx_delay.c:48-127` |
| REV decay/RT60 | `RT60 = (3/|log10 g|)×D/44100`; PLATE 0,5..6 s | `fx_reverb.c:62-65,8-18` |
| REV shimmer | pitch 0..+2 oitavas; loop máx. 0,85 | `fx_reverb.c:8-18,74-101` |
| AMP tone | 300/2000/4000 Hz ±8 dB; 5000 Hz ±6 dB; GAIN ±15 dB | `pa_audio_core.c:77-145` |
| Tuner ref | 430..450 Hz (default 440); bypass 0..100 (default 100) | `tuner.c:37-38` |
| Drums BPM / nível | 40..240; 100 % = -3 dB | `pa_drums.h:29-38,92-96` |
| Velocidade de pattern | X=120 / x=100 / o=80 / g=44 | `gen_drum_patterns.py` |

**[I]** Para parâmetros de DYN/DRIVE/EQ/DLY/REV cuja lei exata de 0..100 não apareceu como
fórmula fechada no trecho lido, a conversão provável é linear (ou log para tempo/frequência)
entre os extremos citados; validar no editor/`pa_*_display` antes de considerar exato.

## 12. Reutilizável e portável

- **Núcleo de ponto fixo** [F]: `custom-fw/src/dsp/fixedpoint.h` define `q21_mul`
  (`(a*b + round) >> 21`), saturação, TPDF dither de alta-passagem
  (`pa_prng_tpdf`/`q21_quantize_dither`) e `mac_block` (coeficientes alternados `>>7`);
  independente de hardware.
- **Oversampling** [F]: `custom-fw/src/dsp/pa_oversample.h` implementa HIIR de 2 estágios
  allpass half-band (44,1→88,2→176,4 kHz), coeficientes gerados por
  `tools/hb_design.py`; reutilizável em drives e outros estágios.
- **Filtros/ativação** [F]: biquad Q21 com versão asm pi32v2 e fallback C; LUTs de 512
  knots para sigmoid/tanh (17 bits, interpolação Q28, `tools/gen_act_luts.py` → 4 KB).
- **Acelerador HW com fallback** [F]: `hw_accel.c`/`pa_hw_accel.h` usa o bloco
  `0x01EE0400` + bloco de comando em SRAM e timeout de READY → CPU; portável por
  abstração do acesso.
- **Convolução/FFT** [F]: `fft_conv.c` é C puro (radix-4/real split, MAC bin-outer),
  usado no CAB e no benchmark; pode rodar em host/WASM.
- **NAM** [F]: `nam_engine.c`/`pa_wavenet.c` têm caminhos float e Q21, com `PA_HOST_BUILD`,
  `PA_HOST_SIM`, `__wasm__` etc.; o blob e o parser WAVE/LMT/GRU são testáveis em host
  (`tools/pack_nam_am3.py`). O modo `PA_NAM_FLOAT 1` isola a matemática de GRU para
  plataformas sem o acelerador.
- **Drums/Tuner** [F]: `drums_synth.c`, `drum_codec.h` e `tuner.c` não dependem de
  periféricos (buffers e parâmetros puros), apenas do contrato de bloco e do estado `pa_*`.
- **Medição/telemetria** [F]: `cpu_meter.c` recebe a função de clock por injeção
  (`pa_cpu_meter_set_clock`), permitindo o mesmo código em device, emulador e WASM;
  `pa_evlog` e os bancos SRAM (`0x01C7D4E0`, `0x01C7E740`) são ferramentas de debug.
- **Emulador/WASM** [F]: `emu_bridge.c` e `pa_wasm.c` expõem o motor (`pa_audio_core_process_half`),
  SysEx e UI para testes de integração; `PA_HOST_SIM` remove caminhos de HW; o build de
  firmware usa `app.ld` para RAM/POOL (`custom-fw/app.ld`).
- **Configuração de build** [F]: `pa_config.h` controla `PA_BLOCK_N`, `PA_FW_VERSION`
  (119), `PA_DSP_POOL_BYTES` (147 456), `PA_NAM_HIDDEN/INPUT`, `PA_IR_MAX_TAPS` (2048),
  `PA_FEAT_FREE_ON_BYPASS`, `PA_FEAT_CPU_METER`, `PA_FEAT_SMP_CPU1` (0),
  `PA_FEAT_DRUMS`, `PA_BLE` (0), `PA_HOT_RAM` (0: código quente não pode chamar funções
  em flash a ±4 MB; precisa de chamadas indiretas) e `PA_RAMFN_ON` (1: loops folha de
  delay/EQ em SRAM `0x01C01000-0x01C01FFF`) (`pa_config.h:14-109`).
- **[I]** Portar para outra MCU exige: (a) substituir o clock/timer e o DMA ALNK; (b)
  respeitar o orçamento de ~8 163 ciclos/amostra (muito apertado para Cortex-M7 sem FPU
  rápido); (c) manter o layout de bloco 64/44,1 kHz; (d) reimplementar os hooks de
  swap/governador e a ISR; (e) o NAM A2-Lite cabe em ~84 KB de RAM e é o candidato mais
  portável; A2-Full não cabe na POOL atual.

## 13. Lacunas e incertezas

- **Clock real da CPU** [D]: `PA_CPU_HZ=360 MHz` é suposição; datasheet do AC791N indica
  320 MHz; todas as porcentagens de carga são ~11 % mais otimistas que em 320 MHz
  (`custom-fw/include/pa_config.h:13-21`). Nenhuma medição física está no repositório.
- **Tabelas de custo inconsistentes** [D]: `pa_dsp_slot_cycles` (modelo) vs
  `k_slot_cost_us` (medido) não batem entre si (ex.: AMP 135 000 ciclos=375 µs @360 MHz
  vs 1 210 µs); a soma dos µs (2 545 µs) excede o bloco (1 451 µs). O uso de cada tabela
  está claro no código, mas a calibração real precisa ser refeita no hardware.
- **Segundo núcleo** [D]: todo o caminho SMP está implementado, porém
  `PA_FEAT_SMP_CPU1=0` (desligado até verificação em AC791N físico,
  `pa_config.h:64`); o comportamento real do core 1 (cache, latência, disputa de barramento)
  não foi validado. A afirmação de 329 MHz também é inferência/comentário de código.
- **Documentação legada** [D]: `pa_fx.h:44-49` fala em 5 delays/6 reverbs/EQ 3 bandas;
  `test/EFFECT_MATRIX.md` fala em 4 dinâmicas/5 delays/6 reverbs; `ARCHITECTURE.md`
  (67 KB) existe mas não foi usado como fonte sem conferência; contagens atuais são
  5/6/7/3/9/7. `pa_wavenet.h` ainda cita A2-Full (removido); `fx_cab_ir.c` mantém o
  caminho Q18/HW antigo atrás de `!PA_CAB_FFT` com comentário do bug de 129 palavras.
- **Lookahead/latência de reverb e drums** [D]: o header de drums fala em 72 amostras a
  44,1 kHz / 1,6 ms enquanto o código usa 36 amostras a 22,05 kHz (≈1,63 ms); conferir a
  unidade correta e eventual latência de lookahead do reverb (a referência a 72/36 pode
  aparecer duplicada em comentários de `pa_drums.h` e `fx_reverb.c`).
- **Mapeamentos de knob** [I]: várias curvas 0..100 (DYN, DRIVE, EQ, DLY, REV) foram
  inferidas como lineares/log entre extremos; funções `pa_*_display`/`pa_*_freq_hz`
  dão a conversão real, mas não foram lidas linha a linha para todos os tipos (ex.:
  `pa_eq_freq_hz`, `pa_mod_rate_mhz`, `pa_dly_time_ms` foram vistos; curvas de GRIT/TONE
  e decay por tipo de reverb não foram totalmente extraídas).
- **Algoritmos internos não esmiuçados** [I]: detalhes numéricos de DUAL/PINGPONG/
  REVERSE/LOFI delay, CLOUD/SWELL/SPRING/PLATE reverb (além dos parâmetros e do tank) e
  os coeficientes exatos dos filtros de CAB LOWCUT/HICUT não foram tabelados aqui; o
  comportamento foi inferido de comentários e da estrutura, não de simulação.
- **NAM** [I]: o auto-tune 9..13 linhas após 6 000 blocos e o fallback de READY do
  acelerador estão descritos no código, mas não há medição publicada do ponto de equilíbrio
  nem da precisão A2-Lite vs A2-Full. O formato `.abkx`/NAM proprietário foi inferido de
  `abkx_to_json.py` e `pack_nam_am3.py`; campos não referenciados nesses scripts podem
  existir sem documentação.
- **SysEx/editor** [I]: o layout de `PA_STATE` (128 B) e os comandos foram lidos do
  header, mas não houve teste de upload ponta a ponta neste levantamento; a compatibilidade
  com o editor web stock depende de `tools/gen_editor_tables.py` e do JSON `TABLES`
  extraído de `ui_app.c` (`--check`).
- **Hardware/áudio real** [I]: comportamento de clip dos amps high-gain (~40 % do rail) é
  nota da matriz de testes, não medição elétrica; ausência de medição de THD/ruído do
  caminho completo (DAC/ADC, pot SARADC, alimentação) e da latência total (bloco + 12
  blocos de crossfade + SMP + buffers DMA) neste relatório.
- **Memória/alocação** [I]: os tamanhos por módulo foram somados a partir dos structs e
  constantes; o mapa de alocação estática completa da POOL (147 456 B) e eventuais
  overlaps de buffers temporários não foram verificados com o linker/map.
- **Compatibilidade de build** [F]/[D]: `PA_HOT_RAM=0` e `PA_RAMFN_ON=1` limitam
  otimizações; claims de custo em µs podem variar com `PA_RAMFN_ON`, `PA_FEAT_*` e o
  compilador/asm pi32v2. Não há placa física disponível para confirmar as estimativas.
