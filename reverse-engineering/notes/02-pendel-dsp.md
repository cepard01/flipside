# Pendel — Motor DSP

Análise estática (somente leitura) do firmware Pendel v1.1.0 (`be86aeb`, 2026-11-13), focado no motor de DSP/áudio do M-VAVE Pocket AMP. Todos os caminhos `path:line` são relativos a `reverse-engineering/_repos/Pendel/`. Onde não há certeza, a afirmação está marcada como **[inferência]**.

---

## 1. Visão geral do grafo e do bloco de áudio

- Grafo lógico do aparelho: `IN → EFX1 → EFX2 → EFX3 → AMP → TAPE` (`README.md:10-20`). No engine isso é `[fonte] → [rack de até 8 slots] → [looper] → [master]`; o metronome é somado depois do engine, e o tuner escuta a entrada bruta em paralelo (`src/dsp/pd_rack.h:31-35`, `src/app/app.c:872-881`).
- A fonte padrão de fábrica é a entrada de áudio (`PD_SRC_INPUT`): o sintetizador virtual existe no código, mas `APP_SOURCE_SELECT` é `0` e o `app_init` seleciona a entrada (`src/app/app.h:26-28`, `src/app/app.c:1338-1339`). Com isso, `app_midi` retorna sem fazer nada (`src/app/app.c:834-837`).
- No hardware (Pocket AMP / AC79), o áudio roda no IRQ `ALNK0` a **44118 Hz**, com **64 frames por meia-buffer** (`firmware/pa/main.c:5-6`, `firmware/pa/main.c:105`, `firmware/pa/main.c:119-141`). A entrada usa apenas o canal esquerdo, tratado como 24 bits “não sign-extended”, convertido para mono 16 bits por `((int16_t)(((int32_t)((uint32_t)in[2*i] << 8) >> 8)) >> 8)` — ou seja, pega os 16 bits mais significativos do valor de 24 bits (`firmware/pa/main.c:129-131`).
- A saída do `app_audio` é estéreo 16 bits (mono duplicado nos dois canais), multiplicada pelo potenciômetro de volume `vol_q15` e deslocada `<< 7` para 24 bits (`firmware/pa/main.c:131-133`). O potenciômetro é lido a cada 20 ms: ADC 0..1023 → `(v - 8) * 33`, com clamp em 0..32767 e dead band nos extremos; o valor inicial é 16384 (`firmware/pa/main.c:111`, `firmware/pa/main.c:502`, `firmware/pa/main.c:555-561`). O `<< 7` coloca o full-scale de 16 bits em metade do full-scale de 24 bits (−6 dB) (`firmware/pa/main.c:6`).
- O “bloco” DSP é `PD_BLOCK = 32` frames (`src/dsp/pd_dsp.h:18`). O hardware entrega 64 frames, mas `app_audio` reparte em blocos de até 32 (`src/app/app.c:872-877`); o orçamento de tempo por bloco de 32 frames é ~725 µs (bloco de 64 ≈ 1451 µs, calculado como `HALF_FRAMES * 1000000 / 44118` em `firmware/pa/main.c:281`).
- Não há alocação dinâmica após o init: estados e buffers vêm de uma arena estática de 336 KiB (`ARENA_BYTES = 336 * 1024`) no `.pool` (`src/app/app.c:29`, `src/app/app.c:118`, `src/app/app.c:1328`). No linker do firmware a seção `POOL` tem `0x59F00` = 368 384 bytes e é compartilhada com canvas/fontes da UI (`firmware/pa/app.ld:6`, `firmware/pa/app.ld:14`).
- O simulador WebAssembly embute o app completo no AudioWorklet e pede `AudioContext({ sampleRate: 44118 })`; o `sim_audio` apenas chama `app_audio` (`sim/index.html:76`, `sim/worklet.js:74-104`, `sim/sim_api.c:33`). O `Makefile` também permite gerar tabelas para outra taxa (`make FS=48000`), mas o engine recusa `sample_rate != PD_FS` (`src/dsp/pd_rack.c:66-67`).
- Pipeline de um bloco (`pd_engine_process`): renderiza a fonte → crossfade de fonte se mudou → rack em série → looper → clamp ±65535 e `master` → `pd_sat16` → estéreo; se `load.now` existir, mede o tempo do bloco (`src/dsp/pd_rack.c:96-127`). No `app_audio`, depois do engine: o metronome é misturado, o tuner é alimentado com a entrada bruta e o ring buffer do scope é preenchido com a saída (`src/app/app.c:872-898`).

---

## 2. Núcleo de ponto fixo, arena e tabelas

### 2.1 Convenções numéricas

- Amostras são `pd_sample = int32_t` em **Q15** (`PD_UNIT = 32768`); parâmetros são inteiros `0..32767` (`PD_PARAM_MAX`) (`src/dsp/pd_dsp.h:16-20`). Entre módulos há headroom: os próprios autores tratam `±65535` como ±2.0 (`LIM 65535` em `src/dsp/pd_effects.c:8-10`; `F_IN`/`F_OUT` em `src/dsp/pd_osc.c:156-160`). A saturação para 16 bits só acontece na saída final (`src/dsp/pd_dsp.h:5-7`, `src/dsp/pd_rack.c:114-117`).
- Multiplicação Q15: `pd_mulq15(a,b) = (a*b) >> 15`, válida para `|a|<2^16`, `|b|<=2^15` (produto em 32 bits) (`src/dsp/pd_dsp.h:58-59`). `pd_sat16` limita a `[-32768, 32767]` (`src/dsp/pd_dsp.h:57`).
- Seno: tabela `PD_SINE[1025]` Q15 (1024 pontos + guarda), interpolação linear com fase de 32 bits: `i = ph >> 22`, `a + (((b-a) * ((ph >> 7) & 0x7FFF)) >> 15)` (`src/dsp/pd_dsp.h:61-67`, `tools/gen_tables.py:25-26`).
- Lookups de 257 pontos (0..256) indexados por parâmetro: `pd_lut16`/`pd_lut32` usam índice `p >> 7` e fração `p & 127`, interpolação linear (`src/dsp/pd_dsp.h:69-80`). O comentário de `pd_lut32` nota que passos acima de 2^25 não cabem em 32 bits; `PD_TIME` tem passos ~16k (`src/dsp/pd_dsp.h:79`).
- `pd_isqrt` calcula `floor(sqrt(x))` bit a bit, sem divisão (`src/dsp/pd_dsp.h:82-96`).

### 2.2 Discrepância importante: aritmética de 64 bits

`pd_dsp.h` afirma “No floating point, no 64-bit multiplies” (`src/dsp/pd_dsp.h:6-7`), e `pd_effects.c` repete “no 64-bit multiplies” (`src/dsp/pd_effects.c:3-4`), mas os filtros e o tuner usam `int64_t`/`uint64_t` em multiplicações:

- SVF: estados e coeficientes são multiplicados em `int64_t` por amostra (`src/dsp/pd_osc.c:168-176`), e `pd_svf_set` usa `(int64_t)g * (g + (q<<9))` e `(g*a1)>>24` (`src/dsp/pd_osc.c:146-153`).
- Ladder/Sallen-Key: `one_pole`, `sat2`, o cálculo de `y4`, `s`, `fb` e `u` usam produtos 64 bits (`src/dsp/pd_osc.c:184-198`, `src/dsp/pd_osc.c:214-252`).
- Tuner: `pd_log2_q16` usa `(uint64_t)m * m >> 30` e o detector usa `uint64_t cum`/`(uint64_t)d * tau * THR_DEN` (`src/dsp/pd_tuner.c:81-96`, `src/dsp/pd_tuner.c:143-155`).

O BSP documenta um bug do AC79/pi32v2 em que multiplicações 32×32→64 inline cercadas de cargas de 16 bits corrompem registradores, recomendando helpers `noinline` (como `mul_q31`) (`firmware/bsp/docs/CPU.md:3-29`). O `firmware/pa/build.sh` não passa `-mllvm -pi32v2-parallel-pack=false` nem força `noinline` nos arquivos DSP; compila o DSP com `-O2` (`firmware/pa/build.sh:28-43`). **[inferência]** isso é um risco de estabilidade não verificado no hardware, não necessariamente um bug observado.

### 2.3 Arena e layout de memória

- `pd_arena_alloc` alinha em 8 bytes, zera o bloco e falha se não couber; `pd_node_make` aloca `state` e depois `mem = mem_size(rate)`, inicializa e devolve `-1` se qualquer um falhar (`src/dsp/pd_core.c:12-33`). Observação: se `state` couber e `mem` não, o espaço de `state` já foi consumido da arena e não é devolvido (`src/dsp/pd_core.c:26-29`).
- Tamanhos medidos no host com as structs/tabelas de 44118 Hz (sondagem de compilação; `state + mem`):

| Módulo | state (B) | mem (B) | total (B) | Observação |
|---|---:|---:|---:|---|
| VA Synth | 120 | 0 | 120 | `pd_modules.c:22-28` |
| Input | 28 | 0 | 28 | `pd_modules.c:288-293` |
| Gain | 8 | 0 | 8 | `pd_modules.c:107-109` |
| Drive | 24 | 0 | 24 | `pd_modules.c:144-149` |
| Filter | 120 | 0 | 120 | SVF + ladder + SK no mesmo estado (`pd_modules.c:215-221`) |
| Delay | 32 | 88 236 | 88 268 | 1 s de `int16` (`pd_modules.c:378`) |
| Fuzz | 24 | 0 | 24 | `pd_effects.c:44-48` |
| Auto Wah | 20 | 0 | 20 | `pd_effects.c:98-101` |
| Crush | 16 | 0 | 16 | `pd_effects.c:156-160` |
| Flanger | 24 | 1 024 | 1 048 | 512 `int16` (`pd_effects.c:210-218`) |
| Phaser | 32 | 0 | 32 | `pd_effects.c:275-279` |
| Tremolo | 12 | 0 | 12 | `pd_effects.c:338-341` |
| Wobble | 32 | 2 048 | 2 080 | 1024 `int16` (`pd_effects.c:383-391`) |
| Noise | 20 | 0 | 20 | `pd_effects.c:445-448` |
| Pitch | 24 | 8 192 | 8 216 | 4096 `int16` (`pd_effects.c:499-514`) |
| Room | 32 | 8 192 | 8 224 | 4096 `int16` (`pd_effects.c:571-579`) |
| Amp | 172 | 0 | 172 | `pd_effects.c:647-661` |
| Looper | 80 | 204 743 | 204 823 | 9 s ADPCM (`pd_looper.c:36-39`) |

- Configuração padrão do app (synth + input + looper + DRIVE + DELAY + GAIN + AMP) ocupa **293 268 bytes** de um pool de 368 640 nos testes (`tests/test_dsp.c:37`, `tests/test_dsp.c:525-583`), deixando ~50 KiB livres dentro dos 336 KiB do app (`src/app/app.c:29`). O `spare[]` guarda até 16 módulos removidos, cujas memórias permanecem na arena (`src/app/app.c:123`, `src/app/app.c:217-252`), então trocar muito o tipo dos EFX pode esgotar a arena; nesse caso `slot_set` retorna `-1` e o chamador ignora o retorno (`src/app/app.c:241-243`, `src/app/app.c:504-507`).
- Tamanhos de alguns tipos no host (para contexto): `pd_engine` 280 B, `pd_slot` 24 B, `pd_rack` 200 B, `pd_metro` 44 B, `pd_tuner` 20 B, `pd_pitch` 12 B.

### 2.4 Tabelas geradas (`tools/gen_tables.py`)

O gerador recebe `--fs` (default 44118, aceita 32000..96000) e emite `PD_FS` e nove tabelas em `pd_tables.h` (`tools/gen_tables.py:4-18`, `tools/gen_tables.py:87-131`):

| Tabela | Tipo | Pontos | Fórmula / uso |
|---|---|---:|---|
| `PD_SINE` | `int16_t` | 1025 | `round(32767 * sin(2π i/1024))` (`gen_tables.py:25-26`) |
| `PD_NOTE_INC` | `uint32_t` | 128 | `min(round(440 * 2^((n-69)/12) / fs * 2^32), 2^31-1)` (`gen_tables.py:28-29`) |
| `PD_SVF_F` | `int16_t` | 257 | `round(32768 * 2 sin(π fc/fs))`, `fc = min(20*2^(10k/256), fs/6)`, Q15 (`gen_tables.py:31-36`) |
| `PD_SVF_G` | `uint32_t` | 257 | `round(2^24 * tan(π fc/fs))`, `fc = min(20*2^(10k/256), 0.45 fs)`, Q24 (`gen_tables.py:38-40`) |
| `PD_TIME` | `uint32_t` | 257 | `max(1, round(fs*0.001*10000^(k/256)))` amostras: 1 ms..10 s (`gen_tables.py:42-43`) |
| `PD_LFO_INC` | `uint32_t` | 257 | `round((0.05*2^(8k/256))/fs * 2^32)`: incremento de fase, 0.05..12.8 Hz (`gen_tables.py:45-48`) |
| `PD_LFO_CHZ` | `uint16_t` | 257 | `round(hz*100)` para exibição (`gen_tables.py:49`) |
| `PD_AP_A` | `int16_t` | 257 | `round(32768*(t-1)/(t+1))`, `t = tan(π min(fc, fs/4)/fs)`, Q15 (`gen_tables.py:51-56`) |
| `PD_TUBE` | `int16_t` | 257 | curva de tríodo 12AX7 (Koren), entrada −2..2, armazenada pela metade (`gen_tables.py:58-85`) |

- Valores de referência a 44118 Hz: `PD_SINE` vai de −32767 a 32767; `PD_NOTE_INC[0] = 795929` (~8.176 Hz), `[69] = 42834798` (440 Hz), `[127] = 1221166927`; `PD_TIME[0] = 44` (~1 ms), `[128] = 4412` (~100 ms), `[256] = 441180` (10 s); `PD_LFO_INC[0]` corresponde a 0.05 Hz e `[256]` a 12.8 Hz; `PD_TUBE[128] = 0`, `[192] = 19724`, `[256] = 25864`, `[0] = −12496` (gerados por `tools/gen_tables.py`).
- Escala de cutoff usada por UI e filtros: índice `v ∈ [0, 32767]` ↔ `k = v*(256/32768)` ↔ `fc = 20 Hz * 2^(10 k/256)`, isto é, 20 Hz..20.48 kHz em 10 oitavas (`src/app/app.c:294-300`, `tools/gen_tables.py:32-40`). `cutoff_hz` na UI usa aproximação cúbica de `2^frac` dentro de 0.1% (`src/app/app.c:294-300`).

---

## 3. Cadeia de sinal: fontes, rack, loop e master

### 3.1 Fonte e crossfade

- `pd_engine_select` ignora seleção inválida ou repetida; ao sair do sintetizador, chama `pd_synth_note_off(state, -1)` (nota qualquer) (`src/dsp/pd_rack.c:75-82`).
- `render_source`: se a fonte é o instrumento, chama o synth (que ignora `in`); se é a entrada, copia `in` (ou zero se `in == NULL`) para `out` e passa por `PD_INPUT` (gain, gate, low-cut) quando presente (`src/dsp/pd_rack.c:84-94`).
- Se `prev != source`, o engine renderiza **a fonte antiga e a nova** no bloco e faz crossfade linear: `g = (i * PD_UNIT) / frames`; `a[i] = mulq15(clamp(a)>>1, g) + mulq15(clamp(b)>>1, PD_UNIT - g)`, depois `a[i] *= 2` (`src/dsp/pd_rack.c:102-111`). O `>>1`/`*2` mantém o produto em 32 bits. Ao fim do bloco, `prev = source`.

### 3.2 Rack: semântica de mix e reordenação

- Até 8 slots; `pd_rack_add` adiciona ao fim com `mix = PD_MIX_WET = 32768` e `on = 1`; `pd_rack_move`/`pd_rack_remove` reordenam/removem (`src/dsp/pd_rack.c:8-41`, `src/dsp/pd_rack.h:10-29`).
- `pd_rack_process`: slot desligado ou `mix <= 0` é pulado; `mix >= 32768` processa in-place e usa só a saída do efeito; `0 < mix < 32768` copia o dry, processa e calcula:
  `buf[i] = dry[i] + ((clamp(buf[i] - dry[i], -65535, 65535) * (mix >> 1)) >> 14)` (`src/dsp/pd_rack.c:43-59`).
  Para `mix < 32768`, o coeficiente efetivo é `(mix >> 1) / 16384 ≈ mix / 32768`. Como vários efeitos já incluem uma parcela de dry na própria saída (fuzz? não; flanger/phaser/pitch/room/wah sim), o “dry” do rack é misturado **novamente**, de modo que mix intermediário não é um crossfade wet/dry clássico em torno de um efeito 100% wet (`src/dsp/pd_effects.c:140`, `src/dsp/pd_effects.c:255`, `src/dsp/pd_effects.c:319`, `src/dsp/pd_effects.c:554`, `src/dsp/pd_effects.c:619`). **[inferência]** isso é intencional para preservar corpo nos efeitos, mas altera a resposta de mix.
- `pd_rack_remove` não libera a memória da arena; o comentário do header diz que o app reutiliza o nó removido quando adiciona o mesmo tipo (`src/dsp/pd_rack.h:27`, `src/app/app.c:232-247`).

### 3.3 Looper, clamp final e master

- O looper é o último estágio antes do master e opera in-place (`src/dsp/pd_rack.c:112-113`). Sua saída é sempre `x + loop`, mesmo em PLAY/OVERDUB (`src/dsp/pd_looper.c:223-249`).
- Master: `m = (clamp(a[i], -65535, 65535) * (e->master >> 2)) >> 13`; para `master = 32768`, `(master >> 2)/8192 = 1.0`; para `master = 26214` (default do app), o fator é `26214/32768 ≈ 0.8` (`src/dsp/pd_rack.c:114-116`, `src/app/app.c:1348`). O resultado é saturado com `pd_sat16` e copiado para os dois canais (`src/dsp/pd_rack.c:114-117`). O `>>2` introduz perda de 1..3 LSB no master e limita o máximo a 32767/32768.
- O master nunca passa de 1.0 (parâmetro 0..32767), mas o sinal interno pode chegar a ±65535 antes do clamp; o ganho de saída do hardware (`vol_q15`) é aplicado separadamente no IRQ (`firmware/pa/main.c:131-133`).
- `app_audio` acrescenta o metronome **depois** da saturação do engine, com nova saturação 16 bits nos dois canais (`src/app/app.c:851-869`). Assim o click não passa pelo master do engine nem pelo limiter do rack; é somado já em 16 bits.

---

## 4. Osciladores, envelope e controle de amplitude

### 4.1 Pitch e oscilador

- Pitch é representado em `1/256` de semitom a partir do MIDI 0 (`note 69 << 8` = A4) (`src/dsp/pd_osc.h:18`). `pd_pitch_inc` limita a `[0, 127<<8]`, separa `n = pitch>>8`, `f = pitch&255`; se `n==127` retorna `PD_NOTE_INC[127]`; senão `a + ((b-a)>>8)*f` (`src/dsp/pd_osc.c:7-15`). A interpolação trunca `(b-a)>>8` antes de multiplicar por `f`, então não é exatamente linear.
- Fase é `uint32_t` (2^32 = um ciclo); incremento por amostra vem de `PD_NOTE_INC` (`src/dsp/pd_osc.h:12-16`, `tools/gen_tables.py:28-29`).
- Quatro ondas (`PD_WAVE_SAW/SQUARE/TRIANGLE/SINE`) (`src/dsp/pd_osc.h:10`):
  - **Saw**: `(ph >> 16) - 32768 - blep(ph, inc)` (`src/dsp/pd_osc.c:42-45`).
  - **Square**: `(ph < 0x80000000 ? 32767 : -32768) + blep(ph, inc) - blep(ph ^ 0x80000000, inc)` (`src/dsp/pd_osc.c:46-49`).
  - **Triangle**: sem BLEP; `t = ph>>16`, `t < 32768 ? 2*t - 32768 : 98303 - 2*t` (`src/dsp/pd_osc.c:50-55`). O campo `tri` da struct (“leaky integrator”) não é usado (`src/dsp/pd_osc.h:14`).
  - **Sine**: `pd_sine(ph)` (`src/dsp/pd_osc.c:56-59`).
- `blep(ph, inc)` é o resíduo polyBLEP para passo de 2 (full scale) em Q15: se `ph < inc`, `-(1 - x)^2` com `x = 1 - ph/inc`; se `ph + inc` estoura (antes do passo), `y^2` com `y = (ph+inc)/inc`; caso contrário 0 (`src/dsp/pd_osc.c:24-36`). A divisão `frac_q15` desloca numerador/denominador para caber em 16 bits, evitando divisão 64 bits (`src/dsp/pd_osc.c:17-22`).

### 4.2 Envelope ADSR

- `PD_ENV_FULL = 1 << 30`; o passo por amostra é `PD_ENV_FULL / PD_TIME[time]` (`env_step`), com `PD_TIME` em amostras (44..441180) (`src/dsp/pd_osc.c:66-69`, `src/dsp/pd_osc.h:31`, `tools/gen_tables.py:42-43`). Sustain é `v << 15` (Q30, 0..~1.0) (`src/dsp/pd_osc.c:71-77`).
- `pd_env_gate(on)`: `on` volta ao estágio ATTACK **do nível atual** (sem zerar, evita clique em retrigger); `off` vai para RELEASE se não estiver IDLE (`src/dsp/pd_osc.c:79-85`).
- `pd_env_block(e, frames)` avança o estado em passos de bloco (não por amostra): ataque `level += a_step*frames` até `PD_ENV_FULL` → DECAY; decay `level -= d_step*frames` até `sustain` → SUSTAIN; release `level -= r_step*frames` até 0 → IDLE (`src/dsp/pd_osc.c:87-118`). A amplitude retornada é `(level >> 15)^2 >> 15`, isto é, `(level/32768)^2 / 32768` em Q15 — curva quadrática (“mais próxima de exponencial”) (`src/dsp/pd_osc.c:119-120`, `src/dsp/pd_osc.h:36-37`).
- O chamador (synth) usa a amplitude do **fim do bloco** como alvo e faz `ramp_gain` linear dentro do bloco a partir do ganho anterior (`src/dsp/pd_modules.c:7-14`, `src/dsp/pd_modules.c:73-79`). Logo a envoltória é atualizada a cada 32 amostras (~0.725 ms) e suavizada por rampa.

### 4.3 `ramp_gain`

`ramp_gain(buf, frames, &cur, target)` calcula `step = (target - cur)/frames` (divisão inteira truncada para zero) e aplica por amostra `buf[i] = (clamp(buf[i], -65535, 65535) * (g >> 2)) >> 13`, que equivale a `x * g / 32768` com headroom para `g` até 4× (`g` máximo 131068 → `g>>2=32767`) (`src/dsp/pd_modules.c:7-14`). É reutilizado por Gain, Drive e Input (com escala própria) (`src/dsp/pd_modules.c:127-133`, `src/dsp/pd_modules.c:203`, `src/dsp/pd_modules.c:355-359`).

---

## 5. Filtros: SVF TPT, ladder e Sallen-Key

Todos compartilham o coeficiente de cutoff `g = pd_lut32(PD_SVF_G, cutoff)` em Q24 = `tan(π fc/fs)`, com `fc` limitado a `0.45 fs` na tabela (`src/dsp/pd_osc.c:142`, `tools/gen_tables.py:38-40`).

### 5.1 SVF trapezoidal (zero-delay feedback)

- Estados `low`, `band` (deslocados `F_SH = 8` bits internamente, isto é, ×256); saída limitada a ±2.0 (`F_LIM = 65535 << 8`) e estados a ±4.0 (`slim`); entrada `F_IN(x) = clamp(x,±65535) << 8`, saída `F_OUT(x) = x >> 8` (`src/dsp/pd_osc.c:156-163`).
- Coeficientes em `pd_svf_set` (`src/dsp/pd_osc.c:144-154`):
  - `q` (Q15) = `65536 - ((res * 62259) >> 15)`: damping de 2.0 (res=0) até 0.1 (res máximo), pois `62259/32768 ≈ 1.9` (`3278/32768 ≈ 0.1`).
  - `d = 65536 + ((g * (g + (q << 9))) >> 32)` (Q16) = `1 + g(g + k)` com `g` e `k = q` em Q24/Q24.
  - `a1 = div_q30(65536, d) = 1/d` (Q30); `a2 = (g * a1) >> 24 = g/d` (Q30); `a3 = (g * a2) >> 24 = g²/d` (Q30).
  - `div_q30(n,d)` faz divisão longa de 30 iterações, sem divisão de 64 bits; se `d==0` ou `n>=d` retorna `1<<30` (`src/dsp/pd_osc.c:125-140`).
- Por amostra (`src/dsp/pd_osc.c:165-180`):
  - `v3 = x - ic2`
  - `band = clamp((a1*ic1 + a2*v3) >> 30, ±F_LIM)`
  - `low = clamp(ic2 + ((a2*ic1 + a3*v3) >> 30), ±F_LIM)`
  - `ic1 = clamp(2*band - ic1, ±2F_LIM)`; `ic2 = clamp(2*low - ic2, ±2F_LIM)` — truque TPT de estado do integrador.
  - Saídas: `LP = low`; `BP = band`; `HP = x - ((q>>1)*band >> 14) - low`, ou seja, `x - k*band - low` com `k = q/32768` (o `q>>1` em Q14 compensa para Q15: `(q/2)/16384 = q/32768`).
- O filtro módulo `PD_FX_FILTER` adiciona **+9.5 dB** nas saídas BP e HP multiplicando por 3 após limitar a ±21845 (`21845*3 = 65535`), para compensar o grave retirado (`src/dsp/pd_modules.c:264-276`).

### 5.2 Ladder de 4 polos (24 dB/oct)

- `G = div_q30(g, g + 2^24) = g/(1+g)` em Q30; `G2=G²`, `G3=G³`, `G4=G⁴`, `H=1-G`; `k = clamp(res) >> 1` em Q12 (0..4.0); estados `c[0]=G³H`, `c[1]=G²H`, `c[2]=GH`, `c[3]=H`; `inv = div_q30(2^26, 2^26 + ((k*G4) >> 16))` = `1/(1 + kG⁴)` (`src/dsp/pd_osc.c:200-212`).
- Por amostra (`src/dsp/pd_osc.c:214-227`):
  - `s = c0*s0 + c1*s1 + c2*s2 + c3*s3`
  - `y4 = (((g4*x + s) >> 30) * inv) >> 30` — solução do laço de feedback para a saída dos 4 polos.
  - `y = sat2(x - ((k * y4) >> 12))`; depois 4 estágios TPT de 1 polo: `y = one_pole(&s[j], G, y)`.
  - saída `F_OUT(clamp(y + ((k*y) >> 13), ±F_LIM))` — compensa `1 + k/2` de grave (`(k>>12)*(y/2)`).
- `sat2(x)`: `t = clamp(x, ±3*one)/2` com `one = 32768 << 8`; `t3 = ((t*t >> 23) * t) >> 23`; retorna `2*(t - (t3*4855 >> 15))`. É um `tanh` cúbico: inclinação 1 em 0, satura em ±2.0 a partir de ±3.0 (`2*(1.5 - (4/27)*3.375)=2.0`, `4855/32768 ≈ 4/27`) (`src/dsp/pd_osc.c:182-190`).
- `one_pole(s, G, x)`: TPT de 1 polo `y = clamp(s + (G*(x - s) >> 30), ±F_LIM)`, `s = clamp(2y - s, ±2F_LIM)` (`src/dsp/pd_osc.c:192-198`).

### 5.3 Sallen-Key (12 dB/oct) com feedback saturado

- `G = g/(1+g)` (Q30); `K = clamp(res)` em Q14 (0..2.0, pois divide por 16384); `KGH = ((K*G >> 14) * (1-G)) >> 30 = K G (1-G)`; `inv1g = div_q30(2^24, 2^24+g) = 1/(1+g)`; `alpha = div_q30(2^29, 2^30 - KGH)` (Q29, 1..2); `b_lp = ((((K*(1-G) >> 14) >> 1) * inv1g) >> 30)` (Q29); `b_hp = -(inv1g >> 1)` (Q29); `k=K` (`src/dsp/pd_osc.c:229-240`).
- Por amostra: `y1 = one_pole(s0, G, F_IN(x))`; `fb = (b_lp*s1 + b_hp*s2) >> 29`; `u = sat2(((y1 + fb) * alpha) >> 29)`; `y = one_pole(s1, G, u)`; `one_pole(s2, G, (k*y) >> 14)` (o high-pass do laço de feedback); saída `F_OUT(y)` (`src/dsp/pd_osc.c:242-252`).

### 5.4 Desempenho/testes dos filtros

- Testes cobrem resposta LP/BP/HP a 100 Hz/3.4 kHz e 5 kHz, ressonância, estabilidade em combinações de cutoff/resonância, self-oscillation no topo de ressonância (RMS > 100 após 1 s), e precisão de passa-baixa em 5% de ressonância (0.97..1.03) (`tests/test_dsp.c:151-255`, `tests/test_dsp.c:255-277`). O ladder exige atenuação mais rigorosa em 5 kHz (`< 0.0005` vs `< 0.005` nos demais) (`tests/test_dsp.c:238`).

---

## 6. Módulos base: sintetizador, ganho, drive, filtro, input e delay

### 6.1 VA Synth monofônico

- Parâmetros (`PD_SYN_*`): Wave, Tune, Cutoff, Resonance, Env Amount, Attack, Decay, Sustain, Release, Level (`src/dsp/pd_modules.c:18-20`, `src/dsp/pd_modules.h:10-13`). Defaults hardcoded: `{0, 16384, 18000, 8000, 12000, 2000, 14000, 20000, 12000, 26000}`, nota 60, SVF LP (`src/dsp/pd_modules.c:51-62`), idênticos aos defaults da UI (`src/app/app.c:62-67`).
- `syn_set`: `wave = (param * 4) >> 15` (0..3); ADSR via `pd_env_set`; `inc = pd_pitch_inc((note<<8) + ((tune - 16384) * 3072 >> 14))` — Tune cobre ±12 semitons em passos de 1/256 (`3072 = 12*256`) (`src/dsp/pd_modules.c:30-40`).
- `syn_process`: early-out se `env.stage == IDLE && gain == 0` (saída zero, sem renderizar oscilador); senão `amp = env_block(frames)`, renderiza o oscilador, `pd_svf_set(cutoff + mulq15(amp, env_amount), resonance)` e filtra, depois `target = mulq15(mulq15(amp, level), vel << 8)` e `ramp_gain` (`src/dsp/pd_modules.c:64-80`).
- `note_on` limita nota 0..127, velocidade 1..127, recalcula tune e `gate(1)`; `note_off` aceita `note < 0` (qualquer) ou a nota atual e chama `gate(0)` (`src/dsp/pd_modules.c:82-96`).

### 6.2 Gain

- `target = clamp(v) * 4` (0..4× em Q15, `8192` = 0.25× default); `ramp_gain` aplica; reset apenas copia `cur = target` (`src/dsp/pd_modules.c:105-133`, `src/dsp/pd_modules.h:18`).

### 6.3 Drive

- `pre` (Q8) = `256 + ((v * 31) >> 7)`: 1×..~32× (`v=32767` → `8191`, 31.996×) (`src/dsp/pd_modules.c:164-166`).
- `tone` (Q15) = `1500 + ((v * 31267) >> 15)`: de `1500` a `32767` (`src/dsp/pd_modules.c:167-168`). É usado como coeficiente de um one-pole `lp += (x-lp)*tone>>15` após a curva. **[inferência]** em termos de `1 - e^(-2π fc/fs)`, a faixa equivale a ~329 Hz (fechado) até acima de Nyquist (aberto) a 44118 Hz.
- Curva: `x = clamp((clamp(in,±65535) * pre) >> 8, ±32767)`; `y = x - mulq15(mulq15(mulq15(x,x),x), 10923)` = `x - x³/3` porque `10923/32768 ≈ 1/3`; o pico em `|x|=1` é `2/3` (`src/dsp/pd_modules.c:196-199`).
- Após o LP, `((y * 3) >> 1)` = 1.5× de compensação de nível (`src/dsp/pd_modules.c:199`), e `ramp_gain` aplica `level` com make-up `mk = (23593 * 256) / max(isqrt(pre << 8), 16)` (Q15 de `0.72 / sqrt(pre/256)`) e `level = (vol * mk) >> 15` (`src/dsp/pd_modules.c:151-158`). Valores de make-up: `mk = 23593` (0.72) em 1× e `4171` (0.127) em 32×. O comentário diz “root Q8, 16..362”, mas o cálculo real dá `256..1448` (Q8 de 1.0..5.66) e o clamp `root < 16` é inalcançável para `pre >= 256` (`src/dsp/pd_modules.c:155-157`).
- Defaults: Drive 12000, Tone 20000, Level 20000 (`src/dsp/pd_modules.c:182-190`), iguais aos da UI (`src/app/app.c:71-73`).

### 6.4 Filter

- Estado contém SVF, ladder e Sallen-Key; `mode = (v * 5) >> 15` (0..4: LP, BP, HP, LADDER, SALLEN); mudar o modo zera os estados dos três filtros; `flt_set` recalcula apenas o filtro ativo (`src/dsp/pd_modules.c:215-253`, `src/dsp/pd_modules.h:24-25`). Defaults: cutoff 20000, res 6000, mode 0 (`src/dsp/pd_modules.c:255-262`, UI em `src/app/app.c:76-78`).
- `flt_process` despacha para o filtro selecionado; BP/HP recebem o ganho ×3 já citado (`src/dsp/pd_modules.c:264-277`).

### 6.5 Input (buffer stage da entrada)

- Parâmetros: Gain, Gate, Low Cut (`src/dsp/pd_modules.h:28-31`). Defaults: gain 4096, gate 0, low-cut 0 (`src/dsp/pd_modules.c:315-321`, UI `src/app/app.c:68-70`).
- Gain: Q15 de 1× a 8×: `gain = v * 8` (v=4096 → 32768 = 1×; v=32767 → 262136 ≈ 8×) (`src/dsp/pd_modules.c:299-300`). A aplicação final é `ramp`: `out = (clamp(out) * (g >> 3)) >> 12` = `x * g / 32768`, com rampa linear por bloco (`src/dsp/pd_modules.c:355-359`). Com 1× e gate/low-cut desligados a saída é bit-exata (teste em `tests/test_dsp.c:390`).
- Low cut: se `v != 0`, `fc = 20 + (v*380 >> 15)` Hz (20..400 Hz) e `hp_c = fc * 205887 / PD_FS` (Q15; `205887 ≈ 2π*32768`), então `lp += mulq15(x - lp, hp_c); out = x - lp` (high-pass de 1 polo); `v=0` desliga (`src/dsp/pd_modules.c:303-304`, `src/dsp/pd_modules.c:328-336`).
- Gate: `thr = (v * (v >> 2)) >> 15` = `v²/(4*32768)`, faixa 0..8191 (até −12 dBFS; mais fino no início por ser quadrático); `v=0` desliga (`src/dsp/pd_modules.c:301-302`). Follower de pico: `env -= env >> 10` (τ ≈ 1024 amostras ≈ 23.2 ms), `env = max(env, |x|)`; abre com `g += 32768/44` (~1 ms para abrir), fecha com `g -= 32768/2205` (~50 ms) quando `env < thr/2` (histerese de meio threshold); aplicar `mulq15(clamp(x)>>1, g)*2` (`src/dsp/pd_modules.c:337-354`). Ordem: low-cut → gate → gain (`src/dsp/pd_modules.c:323-360`).

### 6.6 Delay (até 1 s)

- Memória: `sr * sizeof(int16_t)` = 88 236 B a 44118 Hz (`src/dsp/pd_modules.c:378`).
- `time`: `target = 1 + v*(len-2)/32767` amostras → 1..44117 amostras (~1 s; exibição 1..1000 ms) (`src/dsp/pd_modules.c:384-385`, `src/app/app.c:317-319`). `feedback = (v * 29491) >> 15`, máximo 0.9 (`src/dsp/pd_modules.c:386-387`).
- `cur` desliza um sample por amostra até `target` (delay “tipo fita”, muda o pitch ao mover o tap) (`src/dsp/pd_modules.c:374`, `src/dsp/pd_modules.c:412-416`). Por amostra: lê `echo = buf[r]`, grava `buf[w] = sat16(in + mulq15(echo, fb))`, saída = `echo` (somente wet; o dry vem do mix do rack) (`src/dsp/pd_modules.c:417-423`).
- Defaults 12000/12000 (`src/dsp/pd_modules.c:398-406`, UI `src/app/app.c:74-75`): tempo de ~16 157 amostras (366 ms); feedback ~0.36. No app, o slot EFX2 (DELAY) nasce com `mix = 9000` (~27.5%) e depois `slot_set` é chamado para EFX3 (`src/app/app.c:1340-1347`).

---

## 7. Efeitos do rack

Helpers comuns em `src/dsp/pd_effects.c`: `lim(x)` limita a ±65535 (`:10`); `soft(x)` é um `tanh` cúbico `t = clamp(x, ±49152)`, `t - (4/27)t³` que satura em ±32768 para `|x| ≥ 49152` (`:12-18`); `rng_next` é xorshift32 (13, 17, 5) (`:20-27`); `tap` lê buffer `int16` de potência de dois com interpolação linear Q8 (`:29-35`); `rate_inc` = `PD_LUT32(PD_LFO_INC, v)` dá taxa de 0.05..12.8 Hz (`:37-38`, `tools/gen_tables.py:45-48`).

### 7.1 Fuzz (`FUZZ_NAMES = Fuzz, Bias`)

- Parâmetros (`src/dsp/pd_effects.c:42`, `src/dsp/pd_effects.h:11`). `Fuzz`: `e = v*8`, `oct = e/32767`, `fr = (e%32767)*2`, `base = (4<<8)<<oct`, `gain = base + (((base>>8)*fr)>>8)`, Q8. Faixa: `4*256 = 1024` (4×, +12 dB) até `4*256*256 = 262144` (1024×, +60 dB); a fração aproxima `2^frac ≈ 1 + frac` (`src/dsp/pd_effects.c:53-57`, `src/dsp/pd_effects.h:11`). `xmax = 0x7FFFFFFF / gain` evita overflow do produto (`:57`).
- `Bias`: `bias = (v * 19661) >> 15` (0..0.6); `neg = 32767 - ((bias*26214)>>15)` (limite inferior de 1.0 até ~0.52) (`:58-61`).
- Processo: `y = clamp((clamp(in,-xmax,xmax)*gain >> 8) + bias, -neg, 32767)`; DC blocker de 1 polo `o = y - x1 + ((y1*32735)>>15)` (polo 0.999); `y1=lim(o)`; saída `(y1*3277)>>15` (0.1×) (`:74-87`). Defaults Fuzz 16000, Bias 6000 (`:66-72`, UI `src/app/app.c:81-82`).

### 7.2 Auto Wah (`Sensitivity, Resonance`)

- `sens = v` (Q15); `damp = 32767 - ((v*29491)>>15)` (damping 1.0..0.1) (`src/dsp/pd_effects.c:103-111`).
- Follower de envelope: `a = clamp(|x|,0,32767)`; `env += a>env ? (a-env)>>7 : (a-env)>>12` (ataque τ≈128 amostras ≈2.9 ms; release τ≈4096 ≈93 ms) (`:132-133`).
- Coeficiente de SVF de Chamberlin: `f = 933 + ((((env*sens)>>15)*1750)>>10)`, limitado a `16334`; `933` corresponde a ~200 Hz (`2 sin(π·200/44118)*32768 ≈ 933`), `16334` a ~3.5 kHz (`:134-136`). SVF: `low = lim(low + (f*band>>15))`; `high = lim(x - low - (q*band>>15))`; `band = lim(band + (f*high>>15))`; saída `(band*26214>>14) + (x>>2)` = `1.6*band + 0.25*x` (`:137-140`). Defaults 20000/20000 (`:119-125`, UI `src/app/app.c:83-84`).

### 7.3 Crush (`Bits, Downsample`)

- `shift = ((v*14 + 16383) >> 15)` bits removidos (0..14 → 16..2 bits); `inc = 65536*32767 / (32767 + v*49)` em Q16, realizando hold de 1..50 amostras (v=0 → `inc=65536`, 1 amostra; v máximo → `≈1310.7`, ~50 amostras) (`src/dsp/pd_effects.c:162-170`, `src/dsp/pd_effects.h:17`).
- `ph` reseta em `65536`; por amostra `ph += inc`; quando `ph >= 65536`, `ph -= 65536`, captura `h = sat16(in)` e quantiza com arredondamento: `((h + half + 32768) >> s << s) - 32768`, com `half = s ? 1<<(s-1) : 0`; saída mantém `h` (`:172-199`). Em `s=0` passa bit-exato (`tests/test_dsp.c:684-695`). Defaults bits 16384 (9 bits), downsample 6000 (~9.7×) (`:174-181`, UI `src/app/app.c:85-86`).

### 7.4 Flanger (`Rate, Feedback`)

- Buffer 512 `int16` (11.6 ms; leitura máxima 291.2 amostras = 6.6 ms) (`src/dsp/pd_effects.c:210-218`). `fb = (v*27853)>>15` (até 0.85) (`:225-226`).
- Delay Q8: `d = 6777 + (((pd_sine(ph)+32768) * 1059) >> 10)`: 6777 Q8 = 26.47 amostras = 0.6 ms; máximo 6777+67 774 = 74 551 Q8 = 291.2 amostras = 6.6 ms (`:250-253`). Por amostra: `wet = tap(buf, 511, w, d)`; `buf[w] = sat16(x + ((wet*fb)>>15))`; saída `((x + wet) * 21299) >> 15` (0.65×) (`:253-256`). Defaults rate 9000, feedback 16000 (`:236-243`, UI `src/app/app.c:87-88`).

### 7.5 Phaser (`Rate, Depth`)

- Quatro all-pass de 1ª ordem; centros na escala de cutoff `PHS_CENTRE = {12126, 15025, 17890, 20717}` (260, 480, 880, 1600 Hz) (`src/dsp/pd_effects.c:272-273`). `span = 655 + ((v*4424)>>15)` (0.2..1.55 oitavas, pois 3277 = 1 oitava) (`:286-287`).
- A cada bloco (não por amostra) calcula `off = (pd_sine(ph) * span) >> 15` e `a[s] = pd_lut16(PD_AP_A, clamp(PHS_CENTRE[s]+off,0,32767))` (coeficiente all-pass `(tan-1)/(tan+1)` Q15) (`:307-310`, `tools/gen_tables.py:51-56`). Por amostra: `y = lim(x + ((fb*11141)>>15))` (feedback 0.34 da última saída); 4 estágios `o = lim(z - ((a[k]*y)>>15)); z = lim(y + ((a[k]*o)>>15)); y = o`; `fb = y`; saída `(((x+y)>>1) * 13107) >> 14` = `0.4*(x+y)` (`:311-320`). `ph += inc * frames` ao fim do bloco (`:326`). Defaults rate 9000, depth 20000 (`:296-302`, UI `src/app/app.c:89-90`).

### 7.6 Tremolo (`Rate, Depth`)

- Por amostra: `g = 32767 - ((depth * ((pd_sine(ph)+32768)>>1)) >> 15)` = `1 - depth*(0.5 + 0.5 sin)`; `out = (lim(in) * g) >> 15`; `ph += inc` (`src/dsp/pd_effects.c:362-372`). Defaults rate 19000, depth 20000 (`:354-360`, UI `src/app/app.c:91-92`). Reset é no-op (`:352`), então a fase persiste entre reutilizações do módulo.

### 7.7 Wobble (`Rate, Depth`) — wow e flutter

- Buffer 1024 `int16` (23.2 ms); base 12 ms = `135518` Q8 = 529.37 amostras (`src/dsp/pd_effects.c:383-391`, `:426`). `depth = (v*22)>>3` (Q8; máximo 90 109 = 352 amostras ≈ 7.98 ms) (`:398-399`).
- Modulação: `m = pd_sine(ph) + ((pd_sine(ph2)*10813)>>15)` (wow ±1 + flutter 0.33×); `ph2` avança `(inc>>3)*58` = 7.25× `inc` (`:421-424`). Delay Q8 = `135518 + ((m*(depth>>2))>>13)`; com `m` máximo ~1.33, o desvio máximo é ~468 amostras (10.6 ms), total ~22.6 ms < 23.2 ms do buffer (`:426`, cálculo a partir das constantes). Escreve `sat16(in)` e lê o tap atrasado (sem dry) (`:425-426`). Defaults rate 12000, depth 8000 (`:409-416`, UI `src/app/app.c:93-94`).

### 7.8 Noise (`Hiss, Crackle`)

- `hiss = (((v*v)>>15) * 1638) >> 15` ≈ `v² * 0.05` (máx ~1637 Q15 ≈ −26 dBFS) (`src/dsp/pd_effects.c:454-455`).
- `thr` (probabilidade por amostra em 2^32): `d2 = (v*v)>>15; thr = d2*524` (máx ≈ 17.17 M ≈ 0.004·2^32) (`:456-458`); `amp = 8192 + ((v*14746)>>15)` (0.25..0.70) (`:459`).
- RNG xorshift32 com seed `0x1234567` (`:470`). Por amostra: se `rng_next() < thr`, gera click `((rng_next()>>16) - 32768) * amp >> 15`; o click decai `c = (c*23593)>>15` (0.72 por amostra); saída `in + uniform(hiss) + c` (`:475-488`). O RNG é consumido todo sample (e mais 2× quando há click), sequência determinística; `reset` só zera `click`, não a seed/estado do RNG (`:463`). Defaults 12000/12000 (`:465-473`, UI `src/app/app.c:95-96`).

### 7.9 Pitch (`Semitones, Feedback`)

- `PIT_RATIO[25]` em Q16 = `2^(s/12)` para `s = -12..12` (`src/dsp/pd_effects.c:501-505`). `pd_pitch_semis(v) = ((clamp(v)*24 + 16383)>>15) - 12` (`src/dsp/pd_effects.h:50`). Default `v = 24576` → `+6` semitons (`src/dsp/pd_effects.c:537`, UI `src/app/app.c:97-98`).
- `step = (65536 - PIT_RATIO[s+12]) * 32` (int32): em escala de fase `2^32 = 2048 amostras`, `32*65536 = 2^21` é exatamente uma amostra, então `ph` avança `(1 - ratio)` amostras por sample (`src/dsp/pd_effects.c:509-510`, `:520`). `fb = (v*26870)>>15` (até 0.82) (`:521-522`).
- Buffer 4096 `int16`. Por amostra: dois taps separados por meia janela (1024 amostras): delay `a` = `(128<<8) + (ph>>13)`, `b` = `(128<<8) + ((ph+2^31)>>13)`; pesos raised-cosine `wa = (32768 - pd_sine(ph + 0x40000000)) >> 1 = 0.5 - 0.5 cos(ph)`, `sh = (a*wa + b*(32768-wa)) >> 15` (`:547-551`). `x = lim(in)`; grava `buf[w] = sat16((soft(x + ((sh*fb)>>15)) * 39322) >> 15)` (ganho 1.2); saída `(x*18022>>15) + (sh*22938>>15)` = `0.55*x + 0.70*sh` (`:552-557`). Defaults +6 semitons, feedback 0 (`:532-539`).

### 7.10 Room (`Size, Decay`)

- Buffer 4096 `int16` (93 ms). `tail = (15000 + v*45000/32767) * PD_FS / 1_000_000` amostras = 15..60 ms; `early = tail/2 + 173` (tap curto com offset ímpar) (`src/dsp/pd_effects.c:571-587`). `fb = (v*23593)>>15` (até 0.72) (`:588-590`). Default size 16384 (~37.5 ms, `tail=1654`, `early=1000`), decay 18000 (fb ≈ 0.396) (`:601-608`, UI `src/app/app.c:99-100`).
- Por amostra: `tail = buf[(w-tail)&4095]`, `early = buf[(w-early)&4095]`, `x = lim(in)`; `damp += ((tail - damp)*5898) >> 15` (one-pole 0.18); grava `buf[w] = sat16(soft(x + ((damp*fb)>>15)))`; saída `x*25559>>15 + early*5243>>15 + damp*17039>>15` = `0.78*x + 0.16*early + 0.52*damp` (`:610-624`).

---

## 8. AMP: modelos, válvula, tone stack, potência e cabinet

### 8.1 Parâmetros e modelos

- Parâmetros (`PD_AMP_*`): Model, Gain, Bass, Mid, Treble, Level, Cab (`src/dsp/pd_effects.h:45`, `src/dsp/pd_effects.c:633`). Modelos `OFF=0, CLEAN=1, CRUNCH=2, LEAD=3` (`src/dsp/pd_effects.h:46`). A UI usa escolha → o app envia os pontos médios `(2v+1)*32768/(2*choices)` (`src/app/app.c:179-190`), ou seja, 4096/12288/20480/28672 para os 4 modelos; o DSP decodifica `model = (v*4)>>15` (`src/dsp/pd_effects.c:682-687`). Cab é escolha OFF/ON: pontos médios 8192/24576; o DSP liga com `v >= 16384` (`src/app/app.c:102-106`, `src/dsp/pd_effects.c:696`). O app nasce com CLEAN, Gain 12000, Bass/Mid/Treble 16384, Level 16384, Cab ON (`src/app/app.c:102-106`), enquanto `amp_init` inicializa em CRUNCH e Gain/Level 16384 e Cab ON (`src/dsp/pd_effects.c:711-728`) — o app sobrescreve os defaults no `app_init`.

- Tabela `AMP_MODEL[]`: `{g_lo, g_hi, g2, hp, miller, tone, power, trim}` (`src/dsp/pd_effects.c:635-645`):

| Modelo | g_lo..g_hi (Q8) | g2 (Q8) | hp (Q15) | miller (Q15) | tone (índice) | power (Q8) | trim (Q8) |
|---|---:|---:|---:|---:|---:|---:|---:|
| OFF | 0 | 0 | 0 | 0 | 0 | 0 | 256 |
| CLEAN | 256..2560 (1..10×) | 0 | 187 (~40 Hz) | 20680 (~7.0 kHz) | 14162 (400 Hz) | 256 (1×) | 820 (3.20×) |
| CRUNCH | 512..10240 (2..40×) | 1536 (6×) | 327 (~70 Hz) | 17790 (~5.5 kHz) | 16454 (650 Hz) | 384 (1.5×) | 128 (0.5×) |
| LEAD | 1024..20480 (4..80×) | 3072 (12×) | 560 (~120 Hz) | 17790 (~5.5 kHz) | 17134 (750 Hz) | 512 (2×) | 100 (0.39×) |

- O ganho do primeiro estágio segue taper quadrático (`gain_q8`): `lo + (((hi-lo) * ((v*v)>>15)) >> 15)`, com `xm = 0x7FFFFFFF / g` (se g≠0) para limitar a entrada e evitar overflow (`src/dsp/pd_effects.c:665-675`). O segundo estágio tem ganho fixo `g2` (0 em CLEAN, 6× em CRUNCH, 12× em LEAD); ambos compartilham o mesmo `miller` do modelo (`:671-674`, `:747`, `:757-759`).
- Frequências derivadas: `hp` é o coeficiente one-pole `2π fc/fs` em Q15 → `fc = (hp/32768)*fs/(2π)` = 40.1/70.1/120.0 Hz; `miller` é `1 - e^(-2π fc/fs)` em Q15 → `fc = -ln(1 - miller/32768)*fs/(2π)` = 7.0 kHz (20680) e 5.5 kHz (17790) (cálculos sobre os números da tabela; comentários em `src/dsp/pd_effects.c:642-644`; `gen_tables.py:35-36` usa a mesma forma).

### 8.2 Estágio de válvula (`tube`)

- Cadeia de pré-amp: high-pass de entrada de 1 polo `hp += ((x - hp)*hp_c) >> 15`; o sinal que entra na válvula é `x - hp` (corta graves antes do ganho) (`src/dsp/pd_effects.c:754-757`).
- Em `tube(stage, x, miller)`: `v = clamp((clamp(x, ±xm) * g) >> 8, ±65535) + 65536` (o deslocamento deixa `v` em 1..131071, ou seja, 0..2 em Q16); índice `i = v>>9` (0..255), interpola `PD_TUBE[i]` com fração `v&511` em 9 bits, e multiplica por 2 porque a tabela é armazenada pela metade (`0.5 = 16384`) (`src/dsp/pd_effects.c:732-736`, `tools/gen_tables.py:58-60`).
- A tabela `PD_TUBE` vem do modelo de tríodo de Koren (`mu=100, ex=1.4, kg1=1060, kp=600, kvb=300`, placa 300 V via 100 kΩ, grade em −1.5 V, condução de grade acima de 0 como `0.4*tanh(eg/0.4)`), normalizada para ganho unitário em repouso e mapeada de `x=-2..2` (`tools/gen_tables.py:61-85`). Por isso a entrada em Q15 `±65536` corresponde a `±2.0`; o clamp em ±65535 limita a faixa da tabela.
- Depois da curva: LP de placa `lp += ((y - lp)*miller) >> 15`; acoplamento (DC blocker) `o = lp - dx + ((dy*32604)>>15)` (pólo 0.995, ~35 Hz); `dx=lp`, `dy=lim(o)`, retorna `dy` (`src/dsp/pd_effects.c:736-741`).
- Se `st[1].g != 0`, o segundo estágio passa pelo mesmo `tube()` com o mesmo `miller` (`:757-759`).

### 8.3 Tone stack (SVF de Chamberlin)

- `tf = pd_lut16(PD_SVF_F, AMP_MODEL[model].tone)` (Q15 = `2 sin(π fc/fs)` em 400/650/750 Hz: valores gerados 14162/16454/17134) (`src/dsp/pd_effects.c:685`, `tools/gen_tables.py:31-36`).
- `TONE_Q = 39322` (1.2 em Q15) (`:663`). Por amostra (`:760-764`):
  - `low = lim(low + ((f*band)>>15))`
  - `high = lim(y - low - ((TONE_Q*(band>>1))>>14))` — o termo de damping é `0.6 * band` (pois `(TONE_Q/16384)*(band/2)`).
  - `band = lim(band + ((f*high)>>15))`
  - `y = (low*wb>>15) + (high*wt>>15) + ((((TONE_Q*(band>>1))>>14) * wm) >> 15)`, com `wb,wm,wt` = parâmetros Bass/Mid/Treble crus (`0..32767`, default 16384 = 0.5×). Com os três em 1.0, `low + high + 0.6*band = entrada` (identidade do SVF); nos defaults 0.5 cada, a saída é ~0.5× a entrada filtrada (`:692-694`, `:760-764`).

### 8.4 Power stage, cabinet e level

- Power stage: `out = soft(clamp(y, ±0x7FFFFF) * pw >> 8)`; `pw` Q8 = 1×/1.5×/2×, e `soft` satura em ±32768 (`src/dsp/pd_effects.c:765`, `:12-18`).
- Cabinet (se `cab`): três SVFs em cascata com coeficiente fixo: HP a 6553 (80 Hz) com ressonância 22420 → damping ≈0.70; LP1 e LP2 a 25602 (4.5 kHz) com ressonância 10103 → damping ≈1.414 cada (dois pólos de 12 dB/oct → 24 dB/oct no topo) (`src/dsp/pd_effects.c:716-720`, `:770-774`). A conversão res→damping é a mesma do SVF (`q = 65536 - ((res*62259)>>15)`, `src/dsp/pd_osc.c:147`).
- Level: `amp_set` guarda o parâmetro cru `0..32767` (`:695`); a aplicação faz `out = lim((((lim(out) * g) >> 16) * trim) >> 8)` com `g` rampeado linearmente no bloco (`:775-780`). Como `g>>16` vai de 0 a ~0.5, o “level” máximo é 0.5× antes do `trim` do modelo (`0.8× CLEAN`, `0.125× CRUNCH`, `0.098× LEAD` no default 16384). O comentário do estado diz “Q16: 0 .. 0.5x (the power stage's full swing to -6 dBFS)” (`:660`).
- Modelo OFF retorna `out[i] = in[i]` antes de tudo, bit a bit, ignorando cab e level (`:749-753`; teste em `tests/test_dsp.c:827`). Observação: trocar de modelo não chama `amp_reset`; estados de HP, válvula e tone persistem durante a troca (`:682-687`), o que pode gerar transiente **[inferência]**.

---

## 9. TAPE: looper de 9 s com IMA ADPCM

### 9.1 Capacidade, layout e estados

- `PD_LOOPER_SECONDS = 9` (sobrescrevível em compilação), `PD_LOOPER_BLOCK = 256` amostras, `PD_LOOPER_FADE = 64` amostras (`src/dsp/pd_looper.h:10-14`).
- Capacidade em amostras: `cap = sr * 9` = **397 062** a 44118 Hz; número de blocos `nb = ceil(cap/256)` = 1552 (`src/dsp/pd_looper.c:34`, `:137-143`).
- `loop_mem(sr) = (cap+1)/2 + nb*(2+2) + 4` = 198 531 + 6 208 + 4 = **204 743 bytes** (`:36-39`; conferido pelo teste). Layout em `loop_init`: `bpred int16[nb]` (2 B/bloco), `codes uint8[(cap+1)/2]` (2 amostras/byte, a primeira no nibble baixo), `bidx uint8[nb]`, `peaks uint8[nb]` (`:22-27`, `:134-145`, `:76-82`). Custo efetivo: 0.5156 B/amostra ≈ 4,125 bits/amostra; payload ADPCM puro = 176,5 kbit/s. O “+4” em `loop_mem` é folga de alinhamento/arredondamento.
- Estados: `EMPTY, RECORD, PLAY, OVERDUB, STOP` (`src/dsp/pd_looper.h:16`). `pd_looper_press` cicla: EMPTY→RECORD (zera len/pos/peak e o encoder); RECORD→PLAY se `len>0` (senão volta a EMPTY; salva o peak do bloco parcial; `gain=0`, `target=32768`, `pos=0`); PLAY→OVERDUB (`enc = dec`); OVERDUB→PLAY; STOP→PLAY do topo (`src/dsp/pd_looper.c:147-182`). `stop`: se RECORD, primeiro fecha o loop com `press`, depois `target=0`, `state=STOP` (`:184-193`). `clear` reseta para EMPTY (`:195`). `pd_looper_length` retorna 0 em EMPTY ou durante a primeira gravação em RECORD (`:197-201`).
- Auto-fechamento: durante RECORD, ao chegar em `pos == cap` (9 s), chama `press` e fecha o loop (`:229-234`). O teste grava 9 s e verifica `len == PD_FS * 9` (`tests/test_dsp.c:515-519`).

### 9.2 Codec IMA ADPCM

- Tabela `STEPS[89]` padrão IMA (7, 8, 9, …, 32767); `INDEX_STEP[8] = {-1,-1,-1,-1,2,4,6,8}` (`src/dsp/pd_looper.c:11-18`).
- `adpcm_step`: `st = STEPS[idx]`, `d = st>>3`; se bit 2 do código, `d += st`; se bit 1, `d += st>>1`; se bit 0, `d += st>>2`; `pred = clamp(pred ± d, -32768, 32767)` (sinal = bit 3); `idx = clamp(idx + INDEX_STEP[code&7], 0, 88)` (`:41-53`). O preditor é **absoluto** (não diferencial de bloco): o estado pred/idx é salvo a cada 256 amostras em `bpred`/`bidx` (`:20`, `:85-106`).
- `adpcm_code` (encoder): `d = x - pred`; bit 3 = sinal; comparação gulosa com `st`, `st>>1`, `st>>2` para os bits 2,1,0 (`:55-74`). É o encoder IMA canônico; não há busca de erro nem ruído shaping.
- `encode`: no início de bloco (`pos % 256 == 0`) grava `enc.pred`/`enc.idx` em `bpred`/`bidx`; codifica `sat16(x)`, escreve o nibble e devolve o `pred` reconstruído (o que o decoder lerá) (`:84-94`). `decode`: no início do bloco carrega `dec.pred/idx` do bloco e, se o estado é OVERDUB, copia `enc = dec`; devolve `adpcm_step(dec, código)` (`:96-106`).
- O comentário afirma que re-codificar uma amostra decodificada devolve o mesmo código, então overdub de silêncio preserva o loop (`:7-10`); há teste específico (`tests/test_dsp.c:482-499`).

### 9.3 Reprodução, overdub, fade e costura

- Por amostra (`loop_process`, `src/dsp/pd_looper.c:223-250`):
  - Em RECORD: `track_peak(encode(x))`, `pos++`, saída = `x` (monitoração direta); se `pos==cap`, fecha.
  - Fora de RECORD: `gain` aproxima `target` em `step = 32768/64 = 512` por amostra (fade de 64 amostras ≈1.45 ms ao iniciar/parar; `:226`, `:236-239`). Se `len==0` ou (`gain==0 && state==STOP`), saída=`x` e `pos` não avança (`:240-243`).
  - `y = decode(l)`; em OVERDUB, `encode(y + x)` é gravado na mesma posição e o pico é acompanhado sobre o valor re-codificado; em PLAY o pico é acompanhado sobre `y` (`:244-245`).
  - Saída = `x + mulq15(mulq15(seam(l,y), gain>>1) * 2, level)` (`:246`). O `gain>>1` e o `*2` reduzem o produto a 32 bits mantendo escala 1.0 em `gain=32768`; o `level` (Q15) multiplica a camada do loop (`:120-124`, `:246`). Observação: durante OVERDUB, a nova camada `x` entra no monitor em unidade, sem `level` nem fade do loop; só a camada antiga `y` passa por `seam`, `gain` e `level`.
  - `pos++`; se `pos >= len`, volta a 0 (`:247-248`).
- `seam(l, y)`: `n = min(64, len/2)`; para `pos` fora das bordas retorna `y`; na primeira borda escala por `pos/n` (Q15); na última, por `(len-1-pos)/n`; fade linear de 64 amostras nas duas pontas (`:212-221`). Para loops muito curtos (`len < 128`), `n = len/2`; casos extremos: `len=1` cai na região “interior” (`n=0`, retorna `y` antes de dividir); `len=2` tem `n=1` e os dois únicos samples ficam com fator 0 (`:215-220`).
- `track_peak`: `|y| >> 6` limitado a 255, máximo por bloco de 256, gravado ao fim do bloco ou do loop; serve ao desenho da waveform na UI (`:108-118`, `src/dsp/pd_looper.c:26`). `pd_looper_peek` devolve `len` (em RECORD devolve `pos`), `pos`, `cap` e o ponteiro de peaks (`:203-210`).
- Teste de SNR do codec: **45.9 dB** no sinal de teste (4-bit ADPCM, 9 s), com salto de costura <2000 (`tests/test_dsp.c:437-480`).

---

## 10. TUNER e METRONOME

### 10.1 Tuner: front-end, YIN e refinamento

- Localização: escuta a **entrada bruta** (não a saída), independente do engine; o áudio segue normalmente (`src/app/app.c:877-881`, `:560-573`). O buffer de 1024 `int16` do tuner é o mesmo `ring_buf` do scope (2 KiB), por `_Static_assert`; quando o tuner está aberto o scope não é desenhado e, ao fechar, o ring é zerado (`src/app/app.c:153-168`, `:568-571`). O tuner só consome amostras enquanto `tuner_on` (`src/app/app.c:877-881`).
- `pd_tuner_feed`: entrada `x = in * 16` (Q4, escala +12 dB para preservar resolução), dois one-poles em cascata com `LP_A = floor(4096*9425/(44118+9425)) = 721` (Q12 ≈ 0.1760; filtro de decimação ~1.5 kHz), depois média de 4 amostras (`PD_TUNER_DEC = 4`) com `/64` e `sat16` para preencher o buffer (`src/dsp/pd_tuner.c:5-6`, `:22-50`, `src/dsp/pd_tuner.h:15-25`). Taxa decimada ≈ 11 029.5 Hz (“11 kHz”), buffer de `N = 1024` amostras ≈ 92.8 ms, janela de diferença `W = 512`, `MAXLAG = 440` (período máximo ≈ 440/11029.5 s → 25.07 Hz) (`src/dsp/pd_tuner.h:15-18`). O filtro continua rodando enquanto o buffer está cheio, para não haver degrau quando recomeça (`src/dsp/pd_tuner.c:30-31`, `:43-49`).
- `pd_tuner_detect` (`src/dsp/pd_tuner.c:122-193`):
  1. Remove a média dos 1024 pontos e mede o pico `peak` do desvio; se `peak < 128` (≈ −48 dBFS em escala int16) retorna 0 (`:124-135`, `:7`). Normaliza para pico 1023: `s = (1023<<16)/peak`, `x[i] = ((x[i]-mean)*s)>>16` (`:136-138`).
  2. YIN sobre janela de 512: para `tau = 1..440`, `d(tau) = Σ_{j=0..511, passo 2} (x[j]-x[j+tau])²`; acumula `cum`; dispara `hit` no primeiro `tau >= 2` com `d*tau*100 < 18*cum` (CMNDF < 0.18); segue até `d >= d1`, guardando `t0 = tau-1`, `d2=d(t0-1)`, `d1=d(t0)`, `d=d(t0+1)` (`:140-158`, `:52-62`). Rejeita se `t0 < 2` (`:159-160`).
  3. Interpola o mínimo da parábola por `vertex_q16(a,b,c) = (a-c)/(2(a+c-2b))` em Q16, com shift para caber em 15 bits antes da divisão e clamp ±0.5 (`:64-79`, `:161`).
  4. Refina em múltiplos do período: `n=1`; enquanto `m = min(2n, floor((LAG_MAX-7)*65536/per))` > n, procura o vale de `diff` perto de `center = round(m*per/65536)` com no máximo 6 passos de descida, interpola o vértice e atualiza `per = v/m`, `n = m` (`:163-175`, `:98-120`). `LAG_MAX = N - W - 1 = 511` (`:99`). Se não achar vale, para.
  5. Converte para nota: `pf = per * 4` (período em Q16 na taxa original); `log2(f)` via `pd_log2_q16(fs) - pd_log2_q16(pf) + 16<<16 - LOG2_C0`, com `LOG2_C0 = 198663` = log2(8.1758 Hz) em Q16 (`:12`, `:177-181`). Rejeita se `pf < 65536` (acima de ~11 kHz) ou `l2 <= 0` (`:180-181`). `c16 = (l2*1200)>>12` (1/16 de centavo acima do MIDI 0); `note = (c16+800)/1600`; rejeita `note > 127`; `off = c16 - note*1600`; `cents10 = (off*10 + sinal*8)/16`; `hz10 = fs16/pf*10 + fs16%pf*10/pf` (`:182-191`).
- `pd_log2_q16(v)`: expoente `e = 31-clz(v)`, mantissa normalizada em Q30, 16 iterações de quadratura (`uint64_t`), Q16; precisão testada < 3/65536 (`src/dsp/pd_tuner.c:81-96`, `tests/test_dsp.c:900`).
- No app, `pd_tuner_poll` é chamado no `app_frame` (~30 Hz): quando `r==1`, se o salto em relação à última leitura for menor que ±400 unidades de 1/16 cent (≈ ±25 cents), faz média pela metade (`tn.c16 += d/2`), senão adota o novo; guarda `hz10` e timestamp. Se `r==0`, mantém o display por `TUNER_HOLD_MS = 600 ms` (`src/app/app.c:978-1002`, `:175`, `src/dsp/pd_tuner.c:195-203`). O display recalcula nota e `cents10` a partir de `c16` (`src/app/app.c:996-1000`).
- Resultados de teste: 366 tons de E1 a E6, com desafinações e níveis, seno: pior erro **0.065 cents**; dente-de-serra: **0.386 cents**; silêncio e ruído rejeitados; análise de E2 em ~460 µs no host (`tests/test_dsp.c:885-979`; saída de execução).

### 10.2 Metronome: relógio, click, follow-loop e mixagem

- Parâmetros: beats 1..8 (default 4), accent (default 1), on (default 0), level Q15 (default 16384); init a 1200 = 120 BPM (`src/dsp/pd_metro.h:11-26`, `src/dsp/pd_metro.c:11-18`). `pd_metro_tempo(bpm10)` limita 100..30000 (10..3000 BPM) e calcula amostras por beat em Q8: `spb_q8 = ((600*PD_FS/bpm10) << 8) + ((600*PD_FS % bpm10) << 8)/bpm10`, isto é, `600*fs/bpm10` em Q8 (a 120 BPM: 22 059 amostras = 0.5 s); ao mudar o tempo, preserva a posição, apenas limitando-a se ultrapassar o novo beat (`src/dsp/pd_metro.c:20-27`). `pd_metro_beats` limita 1..8 e ajusta `beat` (`:29-34`). `pd_metro_restart` marca `start=1` (`:36-39`).
- Click (`click`): se `beat==0 && accent`, usa `NOTE_ONE = 96<<8` (C7, ~2 kHz) e `amp=32767`; senão `NOTE_BEAT = 84<<8` (C6, ~1 kHz) e `amp = accent ? 20000 : 26000` (com acento ligado, os demais beats ficam mais baixos que sem acento); `env=32767`, `ph=0`, `age=0`, `inc=pd_pitch_inc(...)` (`src/dsp/pd_metro.c:7-8`, `:41-49`).
- `pd_metro_process` por amostra: se `start`, zera posição/beat, `ticks++` e dispara click; senão `pos += 256`; se `pos >= spb`, subtrai `spb` (e zera se ainda ultrapassar, embora em operação normal um bloco não pule mais de um beat), avança beat com wrap em `beats`, `ticks++`, click (`:67-84`). O relógio roda mesmo com `on=0` (para os dots do header); `out[i] = m->on ? s : 0` (`:95`, `src/dsp/pd_metro.h:3-5`). O click: `s = mulq15(mulq15(pd_sine(ph), env), mulq15(amp, level))`; `env -= (env>>9)+1` (decaimento multiplicativo com constante ~512 amostras ≈11.6 ms a 44118 Hz, comentário “12 ms to 1/e”); `env` zera se negativo ou se `age >= PD_METRO_CLICK = 2048` (46.4 ms); `ph += inc`; `age++` (`:9`, `:85-94`, `src/dsp/pd_metro.h:12`). `pd_metro_frac` devolve 0..255 de posição no beat, com shift para evitar overflow (`:100-105`).
- Follow-loop: `pd_metro_follow(m, pos, spb)` recebe a posição do loop e o número de amostras por beat (inteiro); calcula `b = pos/spb % beats`; guarda `spb_q8 = spb<<8` (clamp em 0xFFFFFF) e `pos_q8 = (pos % spb)<<8`; se `b != beat`, atualiza `beat = b` e, se `b==0` e `age < 2*PD_BLOCK` (64 amostras), dispara `click` para reacentuar o primeiro beat quando o loop “vira” logo após um beat (`src/dsp/pd_metro.c:51-65`).
- No app (`metro_block`, `src/app/app.c:850-870`): se o looper está em PLAY ou OVERDUB e há `len/beats` inteiro, chama `pd_metro_follow(&metro, pos, len/beats)` com `pos` obtido de `pd_looper_peek`; senão, se estava seguindo ou se `ui.bpm10` mudou, chama `pd_metro_tempo`. Depois `pd_metro_process(&metro, c, n)` e, se `metro.on`, soma `c[i]` aos dois canais 16 bits com `pd_sat16`. O metronome é processado por bloco de até 32 amostras (`src/app/app.c:872-881`).
- **Ordem temporal [inferência]**: `app_audio` processa o engine (que avança o looper) e só depois chama `metro_block`, que lê `pos` já no fim do bloco e o usa como posição inicial do bloco para `pd_metro_process`. Como `pos_q8` reinicia de `pos%spb` a cada bloco e avança `n` amostras, o relógio fica continuamente adiantado em `n` amostras (tipicamente 32 = 0,73 ms) em relação à posição do looper; o click tende a soar ~32 amostras antes do ponto correspondente do loop. O teste de metronome em modo livre mede erro ≤1 amostra em 64 beats (0.00 a 0.96 amostras; `tests/test_dsp.c:986-1009`), mas não cobre esse offset do modo follow.
- Tempo derivado do loop: em `fill_tempo`, quando o loop não está vazio/gravando e o comprimento mudou, escolhe `n = 1,2,4,...,64` como o primeiro `n` com `n*600*PD_FS/len >= 700` (isto é, BPM ≥ 70); grava `ui.loop_beats = n` e `ui.bpm10 = n*600*PD_FS/len` (BPM em décimos) (`src/app/app.c:954-968`). A faixa pretendida é 70..140 BPM; para loops muito curtos (< ~18 907 amostras ≈0,43 s), mesmo `n=1` já passa de 140 BPM; para loops muito longos (>64 beats), fica abaixo de 70 (`src/app/app.c:954-955`, cálculo). Quando o loop é limpo, `ui.loop_len = 0`, mas `ui.bpm10` não é restaurado, então o tempo do último loop permanece como tempo livre (`src/app/app.c:969-970`). Com loop presente, `tempo_step` é bloqueado (`src/app/app.c:411-418`). Ao ligar o click com loop ausente, `metro_click` chama `pd_metro_restart` (`src/app/app.c:420-425`).
- Controles de UI do metronome: CLICK on/off, TEMPO (BPM/LOOP), BEATS 1..8, ACCENT on/off, LEVEL 0..32767; passos de 512/2048 no knob/botões (`src/app/app.c:477-488`, `:384-386`, `:646-650`).

---

## 11. Mapeamento UI → DSP, plataforma, determinismo e QA

### 11.1 Codificação de parâmetros e defaults

- Parâmetro contínuo: armazenado cru `0..32767` e enviado direto ao DSP (`unit_set`, `src/app/app.c:179-190`). Escolha: armazenada como índice `0..choices-1`, enviada ao DSP como ponto médio `(2v+1)*32768/(2*choices)`; o DSP decodifica com `(param*N)>>15` ou comparações de limiar (`src/app/app.c:182-186`, exemplos em `src/app/app.c:102-106`, `src/dsp/pd_effects.c:683`, `:696`, `src/dsp/pd_modules.c:36`, `:241-242`).
- Passo normal do knob/botões L/R: 512 (≈1,56% da faixa); passo “big” após 1 s de repetição: 2048; escolhas sempre ±1 (`src/app/app.c:428-430`, `:522-525`, `:646-650`, `:733-744`). Aceleração do encoder: se mesmo sentido e intervalo < 40 ms, multiplica por `50/gap`, limitado a 8; escolhas ficam em 1 (`src/app/app.c:779-828`). `L+R` reseta o valor focado para o default (`src/app/app.c:528-558`, `:708-712`).
- Defaults da UI (`src/app/app.c:61-107`) conferem com os defaults dos módulos DSP (citados nas seções 6–8), exceto o AMP, cujo default da UI é CLEAN (`src/app/app.c:103`) e o init do DSP é CRUNCH (`src/dsp/pd_effects.c:721-722`), sobrescrito no `app_init`. No arranque: EFX1=DRIVE, EFX2=DELAY com `mix=9000`, EFX3=OFF (o slot contém um GAIN desligado), AMP no slot 3, `master=26214`, `loop_level=32767`, `bpm10=1200` (`src/app/app.c:1340-1350`).
- Defaults de master e tape: `app_master_step` soma ±1024 em `ui.master` (0..32767) e espelha em `eng.master`; `tape_level_add` soma ±512/2048 e envia `PD_LOOP_LEVEL` ao looper (`src/app/app.c:772-777`, `:405-409`). O percentual exibido é `(v*100 + 16383)/32767` (`src/app/app.c:292`).
- Formatação usa as mesmas escalas do DSP: tempo de delay 1..1000 ms (`1 + v*999/32767`), cutoff pela escala 20 Hz·2^(10v/32767), taxa LFO por `PD_LFO_CHZ`, bits `16 - shift`, pitch por `pd_pitch_semis` (`src/app/app.c:294-370`).

### 11.2 Determinismo

- Todo o DSP é inteiro; não há `float`/`double` nos arquivos de `src/dsp` (exceto comentários/tabelas geradas em Python). O ruído usa xorshift32 com seed fixa `0x1234567` (`src/dsp/pd_effects.c:20-27`, `:470`). O `ppd_tuner` usa `uint64_t` nas multiplicações, mas sem ponto flutuante (`src/dsp/pd_tuner.c:89`).
- A ordem de atualização é por bloco; parâmetros são aplicados entre blocos via `set_param` (contrato em `src/dsp/pd_dsp.h:22-24`). Com isso, a saída é determinística para uma mesma sequência de blocos, parâmetros e entradas — não há dependência de tempo de parede dentro do DSP.
- Nem todos os `reset` devolvem o módulo ao estado inicial completo: Delay zera o buffer e alinha `cur`; Flanger/Wobble/Room/Pitch/Pooch zeram buffers mas preservam fases/ponteiros; Phaser zera estados mas não `ph`; Tremolo `reset` é vazio; Noise zera `click` mas mantém RNG; Amp zera estados mas não re-seta parâmetros; Looper `clear` reseta `len/pos/gain/state`, mas não apaga códigos/pred/idx (serão sobrescritos no próximo RECORD) (`src/dsp/pd_modules.c:390-396`, `src/dsp/pd_effects.c:229-234`, `:402-407`, `:525-530`, `:593-599`, `:278-294`, `:352`, `:463`, `:701-709`, `src/dsp/pd_looper.c:126-132`). Reutilizar um módulo do `spare[]` chama apenas `reset`, então parte desse estado transita entre usos (`src/app/app.c:237-247`).
- Concorrência **[inferência]**: no hardware, `app_audio` roda em IRQ e a UI (`app_keys`/`adjust`/`slot_set`/`set_param`) roda no loop principal; não há seções críticas ou atomics em torno dos estados compartilhados (só `tuner_on`, `ring_w`, peaks e `ready` são `volatile`, `src/app/app.c:155-168`, `src/dsp/pd_tuner.h:25`). Escritas alinhadas de 32 bits são atômicas no AC79, mas atualizações multi-campo (modelo do AMP + hp + tf + ganhos; troca de `node` em `slot_set`; reset de filtro ao trocar modo) podem ser observadas no meio pelo ISR por um bloco. Não foi possível confirmar se há mascaramento de IRQ no BSP; é um risco a validar.

### 11.3 Plataforma e build

- O `Makefile` compila o host com `-std=c11 -O2 -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wno-sign-conversion -Werror` e `-fsanitize=address,undefined -fno-sanitize-recover=undefined`, ligando `-lm` (usado pelos testes) (`Makefile:14-18`, `Makefile:32-33`). O firmware compila o DSP com `-O2` no toolchain `pi32v2` (`firmware/pa/build.sh:28-43`), sem os sanitizers.
- O `tests/test_dsp.c` usa `clock_gettime` e `M_PI` (`tests/test_dsp.c:356`, `tests/test_dsp.c:743`). No ambiente desta análise (glibc atual), **`make test` falhou na compilação** porque `-std=c11` estrito não declara `clock_gettime`/`CLOCK_MONOTONIC` nem `M_PI`; compilando os mesmos fontes com `-std=gnu11` (sem alterar o repositório), os 15 grupos de teste passaram: **0 de 891 checks falharam**. Isso é uma questão de portabilidade do harness, não do DSP.
- Tempo de execução no host com `-O2` (referência relativa, não é o chip): engine 0,46% do tempo real em média por bloco (pico ~10–26% conforme execução); custo por amostra dos efeitos entre ~3,6 ns (Crush) e ~26,5 ns (Pitch); Amp LEAD com cabinet ~82–106 ns/amostra (`tests/test_dsp.c:563-582`, `:697-708`, `:829-834`; saída da execução). O firmware mede o tempo real do IRQ de áudio separadamente (`a_us_last/max`, `budget_us`) e expõe no console de status (`firmware/pa/main.c:136-139`, `:275-281`).

### 11.4 Cobertura de QA existente

- 15 grupos: oscillator, envelope, filter, filter modes, delay, rack, input, looper, synth sweep, engine, effects, amp, levels, tuner, metronome (`tests/test_dsp.c:1116-1133`), totalizando 891 checks (`tests/test_dsp.c:1139`).
- Testes de contrato: osciladores conferem cruzamentos por segundo (A4 439..441) e pico; envelope confere 1 s de ataque, sustain e release; filtros conferem respostas, ressonância, self-oscillation e limites; delay confere posição dos ecos; rack confere bypass bit-exato em `on=0`/`mix=0`, mix wet, reordenação, recusa de 9º slot e arena cheia; input confere neutralidade bit-exata, ganho 2× exato, gate e DC (`tests/test_dsp.c:76-434`).
- Efeitos: cada um dos 10 é varrido em 3×3 valores de parâmetros (0, 16384, 32767) com serra de 110 Hz a 2× full-scale + ruído, verificando pico < 4×65536, saída em silêncio ≤ 4 (Noise ≤ 32768), memória ≤ 8448 B; Pitch testa cruzamentos −12/0/+12; Crush testa passagem bit-exata em 16 bits/1×; níveis verificam RMS dentro de ±3.5 dB do dry em cordas dedilhadas a −8 dBFS (`tests/test_dsp.c:615-786`).
- Amp: 4 modelos × 3 valores de parâmetros com pico limitado, silêncio ≤4, OFF bit-exato, e WAVs opcionais (`tests/test_dsp.c:790-847`).
- Looper: gravação, estado, costura <2000, SNR >30 dB (obtido 45.9), overdub de silêncio idêntico, stop/clear, auto-fechamento em 9 s (`tests/test_dsp.c:437-521`).
- Tuner e metronome: cobertura descrita nas seções 10.1/10.2; sanity de `pd_log2_q16`; independência de blocos no metronome (1 sample vs 32); acento no beat 3 (pico 16169/97 cruzamentos vs 9772/48); nível 25% entre 1/3 e 2/3 do de 50%; modo off silencioso com ticks avançando (`tests/test_dsp.c:885-1111`).

---

## 12. Lacunas e incertezas

1. **Ausência de medição no hardware.** Todos os números de tempo (ns/amostra, carga de 0,46%) são do host x86 com `-O2`, não do AC79/pi32v2. O firmware expõe `audio_us`/`audio_us_max` via console (`firmware/pa/main.c:275-281`, `:329`), mas não há dados de execução no repositório. A folga real de CPU a 44118 Hz/32 frames (orçamento ~725 µs/bloco) não é verificável só pelo código.
2. **Multiplicações de 64 bits vs. bug do CPU.** Como visto na seção 2.2, os filtros e o tuner usam `int64_t`/`uint64_t` em multiplicações, apesar do comentário “no 64-bit multiplies”, e o build de firmware não aplica a mitigação sugerida em `firmware/bsp/docs/CPU.md:26-29`. **[inferência]** pode haver risco de corrupção em produção, dependendo de como o compilador gera o código; não há confirmação de crash nos relatos do repositório.
3. **`cpu_pct` sempre 0 no app.** `pd_load` tem `now` e `budget`, e `app_frame` calcula `cpu_pct = eng.load.budget ? peak*100/budget : 0` e zera `peak` (`src/app/app.c:1292-1293`), mas nenhum código do app/firmware atribui `eng.load.now` ou `eng.load.budget` (busca em `src/app`, `src/ui`, `firmware/pa` só encontra `app.c:1292-1293`). Só o teste de engine configura esses campos (`tests/test_dsp.c:563`). **[inferência]** a linha CPU do MENU mostra 0% no aparelho.
4. **Erro/omissão de comentário no Drive.** O comentário de `drv_level` diz `root Q8, 16..362` e que `0.72/sqrt(pre)` é o make-up (`src/dsp/pd_modules.c:151-157`), mas o `isqrt(pre << 8)` com `pre = 256..8191` produz 256..1448 em Q8; o clamp `root < 16` nunca é atingido. O comportamento numérico é consistente com `0.72/sqrt(pre/256)`, só o comentário está impreciso.
5. **Ruído e limites internos.** O efeito Noise soma sem `lim` na entrada nem saturação na saída (`src/dsp/pd_effects.c:475-488`); os testes aceitam pico até 4× full-scale para efeitos (`tests/test_dsp.c:657`). O rack/engine só limitam em ±65535 antes do master e na saída 16 bits; efeitos com feedback (Fuzz com bias, flanger, pitch, room) podem ultrapassar ±2.0 internamente antes desse ponto, e o comportamento de clipping depende da cadeia. Não há teste de clipping auditivo nem de intermodulação entre efeitos em série.
6. **Semântica de mix do rack.** Como os efeitos já contêm dry (flanger/phaser/pitch/room/wah) e o rack mistura `dry + mix*(wet - dry)`, o resultado com mix < 1 não é equivalente a “dry + mix*(efeito puro)” (`src/dsp/pd_rack.c:54-58`, `src/dsp/pd_effects.c:255`, `:319`, `:554`, `:619`). Não há documentação de intenção nem teste de mix intermediário para esses efeitos (os testes de rack usam Drive/Filter; `tests/test_dsp.c:310-350`).
7. **Looper: métricas e bordas.** O SNR de 45,9 dB é de um único sinal de teste (`tests/test_dsp.c:437-480`) e não caracteriza sinais agudos, transientes ou saturação do ADPCM. Não há teste para loops de 1–3 amostras (onde `seam` zera tudo em `len=2`), para mudança de `level` durante a reprodução, nem para a qualidade do overdub acumulado (várias camadas degradam o preditor). Também não há verificação do offset de bloco do follow-loop do metronome (seção 10.2) nem de `metro_follow` quando o loop tem comprimento que não é múltiplo de `beats` (o teste cobre follow com beats fixos em `tests/test_dsp.c:1090-1111`).
8. **Tuner: alcance e casos complexos.** O detector assume sinal monofônico com período bem definido: rejeita `note > 127` e frequências acima de ~11 kHz (`src/dsp/pd_tuner.c:180-185`), tem piso de 25 Hz (MAXLAG 440) e limiar de nível −48 dBFS (`:7`, `:134`). O YIN escolhe o primeiro vale abaixo de 0.18; em sinais com harmônicos fortes ou duas notas, pode escolher um múltiplo/submúltiplo do período — o refinamento multi-período melhora a precisão, mas não há teste de acordes, ruído colorido ou sinais com DC grande. A suavização no app (`d/2` dentro de ±25 cents, `src/app/app.c:983-991`) e o hold de 600 ms são heurísticas sem teste de resposta a bends/vibrato.
9. **Metronome: acento e precisão.** O teste de acento verifica o primeiro beat mais alto/agudo que os demais (`tests/test_dsp.c:1054-1058`), mas o caso `accent=1` com `beats=1`, mudança de beats durante um compasso, ou `follow` com loop que não fecha em barra inteira são pouco cobertos. O erro máximo de 0,96 amostra em 64 beats a 133,7 BPM vem do arredondamento Q8 de `spb_q8` (`src/dsp/pd_metro.c:23-24`, `tests/test_dsp.c:1003-1009`); para tempos muito longos (10 BPM = 2,6 M amostras) o Q8 ainda cabe em 32 bits, mas a deriva por beat é a mesma ordem.
10. **Tempo derivado do loop.** A regra “1,2,4..64 beats na faixa 70..140 BPM” (`src/app/app.c:954-968`) não cobre loops muito curtos (< ~0,43 s, onde 1 beat já passa de 140 BPM) nem muito longos (> 64 beats); o comentário afirma a faixa como se fosse garantida. Além disso, `ui.bpm10` é inteiro em décimos e calculado por divisão inteira (`n*600*PD_FS/len`), então o BPM exibido/gravado é truncado e pode diferir do tempo real do loop quando não há follow ativo; ao limpar o loop, o tempo antigo permanece.
11. **Memória/realocação de efeitos.** O `spare[]` mantém módulos na arena para sempre; trocar tipos repetidamente pode esgotar os ~50 KiB livres (default) ou 336 KiB em configurações com muitos efeitos de delay (Delay 88 KiB, Pitch/Room 8 KiB cada) (`src/app/app.c:123`, `:217-252`, `:1328`). A falha de `slot_set` é silenciosa (`src/app/app.c:504-507` ignora o retorno) e não há teste de esgotamento da arena no app. Também não há verificação de que a UI reage corretamente quando `unit_make` falha em `fx_add` no boot (`src/app/app.c:1340-1343`, retorno ignorado).
12. **Concorrência UI/ISR e estado compartilhado.** Como anotado na seção 11.2, não há proteção explícita para `set_param`/`slot_set`/reset de estado chamados do loop principal enquanto o IRQ de áudio processa; o código do BSP não foi auditado aqui para confirmar se há mascaramento de IRQ. É uma lacuna de validação de robustez, não uma falha comprovada.
13. **Entrada/saída de hardware.** A conversão de entrada de 24 bits para 16 bits descarta os 8 bits inferiores (sem dither/arredondamento) e usa apenas o canal esquerdo (`firmware/pa/main.c:129-131`); a saída duplica mono e aplica o volume do potenciômetro sem suavização temporal (atualizado a cada 20 ms, `firmware/pa/main.c:555-561`), podendo haver degraus de ganho audíveis **[inferência]**. O `<< 7` para 24 bits fixa −6 dB de headroom no DAC (`firmware/pa/main.c:6`, `:132-133`); não há teste de resposta em frequência do path analógico (filtros anti-alias, ADC do potenciômetro).
14. **Simulador.** O worklet assume que o `AudioContext` está em 44118 Hz (`sim/index.html:76`); se um navegador ignorar a taxa pedida e usar 48000 Hz, o DSP continua processando amostras como se fossem 44118 Hz (afinação/velocidade ~8,8% altas) **[inferência]**. O `Makefile` compila o wasm com `-sINITIAL_MEMORY=4194304 -sSTACK_SIZE=131072` (`Makefile:63-67`), compatível com o pool de 336 KiB + UI; não há verificação de taxa em runtime no worklet.
15. **Testes de duração longa e não determinismo aparente.** Não há teste de soak (horas de execução), de overflow de contadores de 32 bits (`ticks` do metronome, `pos`/`len`, `clock_s`), nem de wrapping de fase em LFO/oscillator em execuções longas. O `make test` depende de flags POSIX/`M_PI` ausentes no `-std=c11` (seção 11.3), o que pode mascarar regressões em ambientes limpos.
