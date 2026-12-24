# Pesquisa BLE / áudio BT / loader .fwsc — 2026-12-23

Relatório em português a pedido do Pedro (o resto do repo segue em
inglês). Tudo local: sem push, sem flash, clean-room (fatos de
trace/spec, nenhum código de stock/Onyx/Pendel copiado).

## 1. BLE: trace do stock (emulador 1:1)

Stock oficial, `FM1_BLE_TRACE=1`, 6 s, peer virtual
`2500:connect,2700:midi:903c64,3000:gatt:903e64,3500:rx:9c000000,5000:disconnect`
(3 pacotes RX / 12 bytes confirmados, colunas TX nunca escritas
pelo stock): 1578 acessos logados.

- Antes de advertising-ready (1242 ms): RF 100, janela
  Wi-Fi/BBP 156, baseband BT 574, ICFG 176.
- Advertising (1242–2500 ms): 227 acessos, só baseband BT,
  17 endereços distintos.
- Conectado (2500–5000 ms): 246 acessos, **só as seis palavras
  de status da ISR** (`0x28028/2c/30/38`, `0x2804c/50`) — sem
  porta de colunas, sem janela de descritores/RAM, sem RF, sem
  nenhum registrador de BT clássico/áudio. Depois do disconnect,
  as mesmas seis.

Ou seja: o peer virtual prova o caminho de ack da ISR do stock e
nada além dele. Consumo de payload, GATT, pairing e qualquer
caminho de áudio BT continuam **UNVERIFIED** — falta uma conexão
LL real (ver lista de ausências em `emulator/docs/ble-radio.md`).

A rajada link-open é determinística: 28 escritas idênticas a
1242 ms com e sem peer — colunas 0..16 zeradas, depois
14=`0x0320`, 1=`0x8000`, 15=`0xc000`, 8=`0x41a5`, 6=`0x2000`,
2/7/0 zeradas, 14 zerada, 0 zerada, por fim 14=`0x8000`.
Implementado como teste que repete a sequência verbatim
(`stock_link_open_column_burst_replayed_verbatim`): só a última
escrita vira advertising-ready; estado final das colunas
1=`0x8000`, 6=`0x2000`, 8=`0x41a5`, 14=`0x8000`, 15=`0xc000`,
resto 0. O significado dos valores segue **UNVERIFIED**.

## 2. Áudio BT: camada de frame SBC (só o provável)

Não há transporte BT nem decoder — e o trace acima mostra que o
caminho de áudio do stock nem aparece nos registradores com peer
virtual, então como ele recebe backing track (A2DP clássico?
BLE? parâmetros SBC negociados?) é **UNVERIFIED**.

O que dá pra provar hoje é a fronteira de frame do SBC (codec
obrigatório do A2DP), implementada em `app/flip_bt_audio.c`:
syncword `0x9C`, sample rate, blocos, modo de canal, alocação,
sub-bandas, bitpool (2..250), fórmula de comprimento do frame e
CRC-8 (poly `0x1D`, init `0x0F`) sobre header + join bits (joint
stereo) + scale factors. Antes de codar, a cobertura/init do CRC
e a fórmula foram conferidas contra saída real de encoder
(ffmpeg SBC: streams mono/stereo/joint percorridos frame a frame,
68+75+68 frames, CRC e comprimento exatos em todos). Os testes
em `tests/flip_test.c` fixam vetores reais joint/mono/stereo,
walk de stream concatenado e rejeições nomeadas (sync, bitpool,
CRC de scale factor, CRC de join bit, frame curto).

## 3. Loader .fwsc: matriz de aceitação (loader do emulador)

Evidência só do loader do emulador (`fm1-soc/src/fwsc.rs`);
aceitação pelo loader do vendor continua **UNVERIFIED** e flash
segue bloqueado:

| Pacote | Resultado |
|---|---|
| Stock oficial | aceito, diretório como já traçado, boota |
| FLIPSIDE `make_fwsc.py` (plain ou `--encrypt`) | recusado, agora pelo nome: "FLIPSIDE package (non-vendor container)..." — antes era indistinguível de corrupção |
| Stock truncado (metade, 1000 B) | recusado: "truncated package" |
| Stock vazio | recusado: "too short..." |
| Byte do header do stock invertido | recusado (CRC do header) |
| Marker de identidade invertido | aceito (markers não têm CRC) |
| Byte da área do app / último byte invertido | **aceito e boota** — o unpack não tem CRC do app pra conferir |

O último item é o aviso honesto: "o emulador carrega" prova forma
do container, nunca integridade nem aceitação do vendor.
Implementado: reconhecimento do manifesto FLIPSIDE
(magic/versão/CRC) na recusa + teste
`flipside_package_is_refused_by_name_not_as_corruption`.

## Testes

- `firmware`: `build/flip_test` — RESULT: ALL PASS (inclui a
  seção SBC nova).
- `emulator`: `cargo test --release -p fm1-soc` — 242 passed
  (+3 hwdsp), incluindo os testes novos de BLE e fwsc; CLI
  conferida recusando o pacote FLIPSIDE pelo nome.
- Cross pi32v2: `flipside.bin` recompila com `flip_bt_audio.c`
  nas listas host/cross/teste.

## Continua UNVERIFIED / ausente

Advertising no ar (payload/intervalo/canais), endereço do
dispositivo, pairing/SMP, banco GATT/handles, formato de
descritor RX/TX, papel central (Chocolate Plus/KEYS), transporte
e decoder de áudio BT, parâmetros SBC do stock, aceitação do
pacote FLIPSIDE pelo loader do vendor, SFC contra vetor capturado.
Nada disso foi inventado; próximo passo de evidência é uma
conexão real contra o stock ou fatos de registrador da janela de
descritores.
