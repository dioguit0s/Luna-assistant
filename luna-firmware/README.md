# luna-firmware — Satélite de Borda (Épicos 2 e 4)

Firmware C++/Arduino (PlatformIO) do nó satélite ESP32-S3 do Projeto Luna.
Escuta a wake word **"Hey Luna"** localmente, autentica via HMAC-SHA256, transmite chunks de
20ms ao `luna-server` por WebSocket e reproduz a resposta da Luna no speaker.

> O microfone fica sempre aberto, mas **nada sai pela rede** até a wake word disparar.

## Hardware

Placa **ESP32-S3 N16R8**. Pinagem completa em [`../docs/PINAGEM_EPICO_2.md`](../docs/PINAGEM_EPICO_2.md):

| Módulo | Sinais | GPIOs |
|---|---|---|
| INMP441 (mic, I2S0 RX) | SD / WS / SCK | **12** / 5 / 6 |
| MAX98357A (amp, I2S1 TX) | DIN / BCLK / LRC | 7 / **16** / **17** |
| LED RGB de estado (cátodo comum) | R / G / B | 10 / 13 / 14 |

> O `VIN` do amplificador vai no pino **`5VIN`**, não no 3.3V. E o BCLK/LRC ficam
> em 16/17 (não 8/9): no GPIO8 o amplificador só emitia ruído. O SD do mic saiu do
> GPIO4 (pad danificado nesta unidade) para o **GPIO12**. Detalhes na seção 9 da
> pinagem; o mapa de estados → cores do LED está na seção 4.

## Wake word

Detecção local com [microWakeWord](https://github.com/kahrendt/microWakeWord) sobre o
TFLite-micro que já vem no toolchain pioarduino — **sem dependência nova no `platformio.ini`**.
Os modelos e a procedência estão em [`models/`](models/README.md); a decisão de não usar o
ESP-SR está no [ADR 003](../docs/adr/003-wake-word-engine.md).

Ajustes ficam em [`include/config.h`](include/config.h):

| Constante | Para que serve |
|---|---|
| `WAKE_WORD_ENABLED` | `0` volta ao open-mic (transmite sempre) |
| `WAKE_PROB_CUTOFF` | limiar de disparo — **suba se der falso-positivo** |
| `WAKE_PREROLL_MS` | quanto de áudio anterior ao wake vai junto ao servidor |
| `WAKE_REARM_FEATURES` | janela morta após um disparo |

A cada 5s o serial mostra o custo de manter a escuta ligada:

```
[wake] infer avg=1180us max=2400us load=11.8% p=0.01 | heap_int=190112 psram=780120 stack_hwm=1284
```

`load%` é a fração de um núcleo gasta inferindo. Se passar de ~25%, o primeiro passo é rodar o
modelo streaming a cada 2 features em vez de 1.

> A tabela de partição é a `default_16MB.csv` — o runtime TFLite não cabe na `app0` de 1,25 MB
> da tabela padrão de 4 MB. A partição `nvs` é a mesma, então o segredo gravado na NVS
> sobrevive à troca (não precisa de `erase`).

## Configuração e provisionamento

A configuração do satélite (Wi-Fi, servidor, sala e segredo) vive na **NVS** do ESP32, não
no binário ([`src/ws/ConfigStore.cpp`](src/ws/ConfigStore.cpp)). O `secrets.h` só a
**provisiona**:

```bash
cp include/secrets.h.example include/secrets.h
# edite include/secrets.h: Wi-Fi, IP do servidor, ROOM_ID e WS_AUTH_SECRET
pio run -t upload
```

> `WS_AUTH_SECRET` **deve ser idêntico** ao do `.env` do `luna-server`.
> `device_id` do satélite = MAC do ESP32 (automático).

No boot, cada chave é semeada a partir do valor compilado **só se estiver vazia na NVS e o
valor compilado não for vazio**. Daí:

| Situação | O que acontece |
|---|---|
| Satélite novo, firmware com `secrets.h` real | A NVS é provisionada com tudo; o log mostra `[nvs] … provisionado a partir do secrets.h` |
| Satélite já provisionado, firmware com outro `secrets.h` | **A NVS manda** — o compilado é ignorado. Mudar Wi-Fi no `secrets.h` e regravar não muda nada |
| Binário genérico (campos vazios, ou sem `secrets.h`) num satélite provisionado | Conecta normalmente, com o que está na NVS. É o binário que pode ser publicado (o repositório é público) e o pré-requisito da OTA |
| Binário genérico num satélite novo | Não conecta: o log mostra `[erro] satélite não provisionado` e o LED fica em "sem Wi-Fi" |

O boot loga a configuração em uso, sem senha nem segredo:
`[nvs] config: wifi="minha-rede" servidor=192.168.0.10:8080 sala=quarto segredo=definido`.

**Trocar a sala:** pelo painel, em **Satélites → SALA**, sem cabo e sem recompilar. O servidor
manda `set_config`, o satélite grava na NVS e reconecta na sala nova em poucos segundos
([protocolo](../docs/protocolo-websocket.md#configuração-em-runtime-set_config--config_ack)).
Só com o satélite ocioso: no meio de uma conversa ele recusa com "ocupado".

**Trocar Wi-Fi, servidor ou segredo** (ainda sem canal pela rede):

- `#define LUNA_FORCE_PROVISION 1` no `secrets.h`, gravar, deixar bootar uma vez e **voltar
  para 0**: os valores compilados não vazios sobrescrevem os da NVS. A sala também — confira o
  `ROOM_ID` antes, ou a escolhida pelo painel se perde.
- ou apagar tudo com `pio run -t erase` e gravar de novo com o `secrets.h` real.

> **Binário genérico para publicar:** compile sem `include/secrets.h` (o build avisa com
> `#warning`) ou com todos os campos vazios. Antes de publicar, confira que nenhuma
> credencial ficou nele: `python tools/check_release_binary.py .pio/build/*/firmware.bin`.
> O jeito normal de publicar é a tag `fw-v*` (ver [Lançar uma versão](#lançar-uma-versão-ota)).

## Build / flash / monitor

```bash
pio run                 # compila
pio run -t upload       # grava
pio device monitor      # log serial (115200)
```

**ESP32 clássico (DevKit V1 / ESP-WROOM-32):** env `esp32dev`. O padrão continua sendo o
S3; para a placa clássica passe `-e esp32dev` em todo comando (`pio run -e esp32dev -t upload`).
A pinagem muda sozinha pelo alvo do SDK (`include/config.h`) e está em
[`docs/PINAGEM_EPICO_2.md`](../docs/PINAGEM_EPICO_2.md#10-variante-esp32-clássico-devkit-v1-30-pinos).
Essa placa fica fora da release/OTA: a imagem publicada é de S3, então ela atualiza só por USB.

### Versão do firmware

`custom_fw_version` no `platformio.ini` é a versão (semver) dos builds locais e da release
publicada no merge; a PR sobe ela sozinha (ver [Lançar uma versão](#lançar-uma-versão-ota)). O build (SHA curto do último commit que tocou `luna-firmware/`, `.dirty` com
mudança não commitada) é anexado sozinho por `tools/fw_version.py`. O boot loga
`Firmware: 0.6.0+abc1234` e o satélite anuncia os dois no `device_info`, que é o que aparece
na tela de Satélites do painel. No build de release, os dois vêm da tag
(`LUNA_FW_VERSION`, `LUNA_FW_BUILD`).

## Lançar uma versão (OTA)

Decisões em [ADR 012](../docs/adr/012-ota-de-firmware.md). Resumo: **abrir a PR para a
`main` e fazer o merge.**

1. Na PR, `.github/workflows/version-bump.yml` sobe `custom_fw_version` se ela altera
   `luna-firmware/` (fora Markdown) e commita no branch como `github-actions[bot]`
   (`git pull --rebase` antes do próximo push). `feat` → minor, `fix` e o resto →
   patch, `!`/`BREAKING CHANGE` → major (minor enquanto for 0.x). As labels
   `bump:major`, `bump:minor`, `bump:patch` e `bump:skip` mandam no lugar dos commits.
2. No merge, `.github/workflows/firmware-release.yml` vê a versão nova e cria a tag
   `fw-v<versão>` com a release. Merge sem versão nova (tag já existe) não publica nada.

Tag manual continua valendo (por exemplo, para uma pré-release fora da `main`):

```bash
git tag -a fw-v0.7.0-rc.1 -m "teste da OTA nova"
git push origin fw-v0.7.0-rc.1
```

O workflow compila **sem `secrets.h`** e com
`-DLUNA_RELEASE_BUILD=1` (que falha o build se houver qualquer credencial compilada), roda
o guard de vazamento e publica a GitHub Release com `firmware.bin` + `manifest.json`
(`version`, `build`, `size`, `sha256`, data e changelog). A mensagem da tag anotada vira o
changelog; sem mensagem, entram os commits de `luna-firmware/` desde a tag anterior.
Tag com sufixo (`fw-v0.7.0-rc.1`) sai como pré-release.

Depois, no painel: **Satélites → FIRMWARE**, escolha a versão e `[ ATUALIZAR ]`. O
satélite precisa estar online e em repouso. O LED pisca rápido (azul) enquanto grava;
**não desligue**. Ele reinicia sozinho e reaparece com a versão nova, mantendo sala, Wi-Fi,
segredo e ajustes (tudo na NVS).

- **Primeira vez é por USB:** firmware anterior ao 0.6.0 não entende `ota_start`. Grave
  uma vez com `pio run -t upload`; dali em diante, pelo painel.
- **Imagem ruim volta sozinha:** a imagem nova só vale depois de autenticar no servidor.
  Sem autenticar em 5 min (`OTA_VALIDATE_TIMEOUT_MS`), ou se travar em boot loop, o
  satélite volta para a anterior e o painel mostra "revertido". O log serial mostra
  `[ota] imagem nova … pendente de verificação` e depois `validada` ou `revertida`.
- **Guard de vazamento:** configure no repositório o secret `FW_FORBIDDEN_STRINGS` com o
  SSID, a senha, o IP do servidor e o segredo reais, um por linha — o CI procura cada um no
  `.bin` e recusa publicar se achar. Para conferir um binário local antes de mandar a
  alguém: `python tools/check_release_binary.py .pio/build/esp32-s3-devkitc-1/firmware.bin`
  (confere também os valores do seu `include/secrets.h`).

## Validação faseada

1. **Captura (INMP441):** use `AudioCapture::lastPeak()` (0..32767) para conferir o mic —
   em silêncio fica baixo e estável; falando, sobe. Picos de fundo de escala erráticos
   indicam mau contato nas linhas I2S, não problema de código. Ajuste `MIC_SAMPLE_SHIFT`
   em `include/config.h` se o volume estiver baixo/clipando.
2. **Playback (MAX98357A):** `AudioPlayback::playTone(440, 600)` toca um seno limpo — se
   sair ruído, o problema está no caminho de saída (fiação/pino/alimentação), não nos dados.
   O tom de aviso de offline também valida o speaker (deixe o servidor desligado ~30s).
3. **Rede + Auth:** com o `luna-server` no ar, o serial mostra `auth_ok` e o servidor loga `auth_ok`.
4. **Wake word:** com o servidor no ar e ninguém falando, o `luna-server` **não** deve receber
   `audio_chunk` nenhum. Dizer "Hey Luna" a ~1m e a ~3m: o serial loga `[wake] DETECTADO`, o LED
   sai do azul fraco e fica **sólido**, sai um bipe curto e o servidor passa a receber áudio.
5. **E2E:** "Hey Luna, ligar luz de teste" e ouvir a resposta. Com a paleta atual
   (`LED_NO_GREEN_PALETTE 1`, canal verde morto nos 300Ω) a sequência é azul respirando
   devagar (repouso) → **magenta sólido** (falando) → **vermelho respirando** (parou de
   falar, esperando) → **azul respirando** (Luna respondendo) → azul lento de novo. O que
   distingue os estados é o padrão, não a cor. **Piscar rápido com borda dura** = Wi-Fi
   (vermelho) ou servidor (magenta) fora. Tabela das duas paletas na seção 4 da pinagem.

## Arquitetura

- `captureTask` (core 1): I2S0 → PCM16 → detector (`wakeBuffer`), pré-buffer e fila `txQueue`.
- `wakeTask` (core 0, prio 2): `WakeWord::feed()` → dispara `StateMachine::onWakeWord()`.
- `loop` (core 1, dono único do WS): `ws.loop()`, drena `txQueue` → `sendBIN`, trata frames.
- `playbackTask` (core 0, prio 3): StreamBuffer ← `audio_response` → I2S1.
- `StateMachine`: `IDLE_LISTENING` --wake--> `ACTIVE_STREAMING` ⇄ `RESPONDING`. Quando a resposta
  termina de tocar, `RESPONDING` volta para `ACTIVE_STREAMING` numa **janela de continuação**
  (`FOLLOWUP_*` em `config.h`): dá para responder sem repetir o wake word; se ninguém falar em
  `FOLLOWUP_WINDOW_MS` (6 s), volta a `IDLE_LISTENING`. O teto `RESPONDING_TIMEOUT_MS` (falha)
  vai direto para `IDLE_LISTENING`, sem janela. Em
  `ACTIVE_STREAMING` há uma **janela de escuta com timeout** (`WAKE_LISTEN_*` em `config.h`): se o
  servidor não enfileirar uma resposta, a FSM fecha por silêncio/teto e volta a exigir o wake word,
  em vez de ficar presa transmitindo.

A inferência roda com prioridade **abaixo** do playback de propósito: se a CPU apertar, quem
atrasa é a detecção, não o áudio que está tocando.

O protocolo WebSocket segue exatamente `luna-server/src/ws/` e `luna-client-test/src/protocol.ts`.
