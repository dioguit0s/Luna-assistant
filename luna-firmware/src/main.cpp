#include <Arduino.h>
#include "config.h"
#include "version.h"

// secrets.h só provisiona a NVS (ver ConfigStore.h). Sem ele, ou com campos
// vazios, sai um binário genérico: funciona num satélite já provisionado e é
// o único tipo de binário que pode ser publicado (repositório público, OTA).
//
// LUNA_RELEASE_BUILD (definido pelo workflow firmware-release.yml) torna isso
// obrigatório: o build de release falha se houver secrets.h ou qualquer valor
// compilado não vazio. É a primeira barreira; a segunda é o guard do CI que
// procura credenciais no .bin (tools/check_release_binary.py).
#if defined(LUNA_RELEASE_BUILD) && __has_include("secrets.h")
#error "build de release com include/secrets.h presente — o binário publicado não pode carregar credencial"
#endif
#if __has_include("secrets.h")
#include "secrets.h"
#else
#warning "include/secrets.h ausente — binário genérico, só funciona em satélite já provisionado"
#endif
#ifndef WIFI_SSID
#define WIFI_SSID ""
#endif
#ifndef WIFI_PASS
#define WIFI_PASS ""
#endif
#ifndef LUNA_HOST
#define LUNA_HOST ""
#endif
#ifndef LUNA_PORT
#define LUNA_PORT 0
#endif
#ifndef LUNA_WS_PATH
#define LUNA_WS_PATH "/"
#endif
#ifndef ROOM_ID
#define ROOM_ID ""
#endif
#ifndef WS_AUTH_SECRET
#define WS_AUTH_SECRET ""
#endif
#ifndef LUNA_FORCE_PROVISION
#define LUNA_FORCE_PROVISION 0
#endif

#ifdef LUNA_RELEASE_BUILD
// sizeof("") == 1: cada literal precisa ser a string vazia.
static_assert(sizeof(WIFI_SSID) == 1, "release: WIFI_SSID precisa ser vazio");
static_assert(sizeof(WIFI_PASS) == 1, "release: WIFI_PASS precisa ser vazio");
static_assert(sizeof(LUNA_HOST) == 1, "release: LUNA_HOST precisa ser vazio");
static_assert(sizeof(ROOM_ID) == 1, "release: ROOM_ID precisa ser vazio");
static_assert(sizeof(WS_AUTH_SECRET) == 1, "release: WS_AUTH_SECRET precisa ser vazio");
static_assert(LUNA_PORT == 0, "release: LUNA_PORT precisa ser 0");
static_assert(LUNA_FORCE_PROVISION == 0, "release: LUNA_FORCE_PROVISION precisa ser 0");
#endif

#include "esp_heap_caps.h"
#include "esp_system.h"
#include "freertos/stream_buffer.h"

#include "audio/AudioCapture.h"
#include "audio/AudioPlayback.h"
#include "fsm/StateMachine.h"
#include "ota/OtaUpdater.h"
#include "ui/StatusLed.h"
#include "wake/WakeWord.h"
#include "ws/LunaWsClient.h"
#include "ws/ConfigStore.h"
#include "ws/WifiManager.h"

// --- Estruturas de troca entre tasks ---
struct AudioChunk {
  int16_t samples[CHUNK_SAMPLES];
  uint16_t count;
};

static QueueHandle_t txQueue = nullptr;          // captura -> envio WS
static StreamBufferHandle_t playbackBuffer = nullptr; // recepção WS -> speaker
static StreamBufferHandle_t wakeBuffer = nullptr;     // captura -> detector de wake word
static TaskHandle_t wakeTaskHandle = nullptr;

static uint32_t seqCounter = 0;
static bool wsStarted = false;       // já tentou iniciar o WS (uma vez, no 1º Wi-Fi)
static bool wsClientRunning = false; // o WS de fato foi iniciado (config completa)
static uint32_t lastPingMs = 0;
static uint32_t lastAuthedMs = 0;
static uint32_t lastWarnMs = 0;
static uint32_t lastWakeStatsMs = 0;

#if WAKE_CLIP_UPLOAD
// --- Coleta de clipes de wake (WAKE_CLIP_UPLOAD em config.h) ---
// clipRing: últimos WAKE_CLIP_MS que o detector ouviu. Só o captureTask mexe.
static AudioChunk *clipRing = nullptr;
static size_t clipRingHead = 0;
static size_t clipRingCount = 0;
// clipPending: o ring congelado no disparo, esperando o fim do turno para subir.
// Posse por clipState: FREE -> READY só no captureTask (depois de preencher),
// READY -> FREE só no loop() (depois de enviar). Os demais campos só são
// escritos por quem tem a posse naquele momento.
enum : uint8_t { CLIP_FREE = 0, CLIP_READY = 1 };
static AudioChunk *clipPending = nullptr;
static volatile uint8_t clipState = CLIP_FREE;
static size_t clipPendingCount = 0;
static uint32_t clipId = 0;
static float clipProb = 0.0f;
static uint16_t clipNextPart = 0;
// Verdadeiro do disparo até o turno acabar: só nessa janela um speaking_start
// conta como "este wake teve resposta". Escritos no loop() (onSpeakingStart e
// pumpWakeClip) e uma vez no captureTask, antes de clipState virar READY.
static volatile bool clipTurnOpen = false;
static volatile bool clipResponded = false;
// captureTask levanta quando um wake chega com o clipe anterior ainda pendente;
// o loop() consome (loga e fecha clipTurnOpen).
static volatile bool clipDropped = false;
#endif

// Motivo do boot anterior. Distingue de graça três coisas que se parecem no
// comportamento e agora também no LED: queda de alimentação (o amplificador em
// rajada mais o pico de TX do Wi-Fi passam do que a porta USB entrega — ver
// seção 5 da pinagem), travamento por watchdog e crash de software. Sem isto,
// todo reset espontâneo vira "a Luna parou de responder" sem pista nenhuma, e a
// primeira suspeita cai no LED novo justamente porque ele é o que se vê.
static const char *resetReasonStr(esp_reset_reason_t r) {
  switch (r) {
  case ESP_RST_POWERON:   return "power-on";
  case ESP_RST_EXT:       return "reset externo (botão)";
  case ESP_RST_SW:        return "reset por software";
  case ESP_RST_PANIC:     return "PANIC — exceção não tratada";
  case ESP_RST_INT_WDT:   return "watchdog de interrupção";
  case ESP_RST_TASK_WDT:  return "watchdog de task";
  case ESP_RST_WDT:       return "watchdog";
  case ESP_RST_DEEPSLEEP: return "saída de deep sleep";
  case ESP_RST_BROWNOUT:  return "BROWNOUT — alimentação caiu";
  case ESP_RST_SDIO:      return "SDIO";
  default:                return "desconhecido";
  }
}

// ============================================================================
// Callbacks do servidor (executam no contexto do loop principal via ws.loop())
// ============================================================================
static void onAuthOk() {
  StateMachine::reset(); // recupera se a conexão caiu durante RESPONDING
  // Primeiro boot depois de uma OTA: autenticar é a prova de que a imagem nova
  // funciona (Wi-Fi, NVS, segredo, protocolo). Só aqui o rollback é cancelado.
  OtaUpdater::onAuthenticated();
  Serial.println("[luna] autenticado — aguardando wake word");
}

// set_config (troca de sala pelo painel) só é aplicado com o satélite parado:
// trocar no meio de um turno derrubaria a resposta em curso. Em open-mic a FSM
// fica em ACTIVE_STREAMING para sempre — ali só RESPONDING conta como ocupado,
// senão a sala nunca poderia ser trocada. Ver docs/protocolo-websocket.md.
static bool configBusy() {
  switch (StateMachine::current()) {
  case StateMachine::State::IDLE_LISTENING:
    return false;
  case StateMachine::State::ACTIVE_STREAMING:
    return StateMachine::wakeWordAvailable();
  case StateMachine::State::RESPONDING:
  default:
    return true;
  }
}

// ota_start: mesma regra do set_config — só com o satélite em repouso. No meio
// de um turno a OTA derrubaria a resposta em curso, e reiniciar no fim dela
// cortaria a próxima. Ver docs/protocolo-websocket.md.
static const char *onOtaStart(const char *url, const char *version, const char *sha256,
                              uint32_t size) {
  if (configBusy()) return "ocupado";
  return OtaUpdater::start(url, version, sha256, size);
}

// Progresso e desfecho da OTA, do loop() (único dono do WebSocket). A task de
// download só escreve números; quem fala com o servidor e reinicia é daqui.
static void pumpOta() {
  static int lastSentPct = -1;
  static uint32_t lastSentMs = 0;
  static uint32_t rebootAtMs = 0;
  const uint32_t now = millis();

  if (rebootAtMs != 0 && (int32_t)(now - rebootAtMs) >= 0) {
    Serial.println("[ota] reiniciando na imagem nova");
    LunaWsClient::disconnectNow();
    delay(100);
    ESP.restart();
  }

  if (OtaUpdater::finished()) {
    // Com o WebSocket caído, espera reconectar para contar o desfecho — mas não
    // para sempre: gravada, reinicia de qualquer jeito (o device_info da versão
    // nova é a confirmação que vale para o servidor).
    const bool authed = LunaWsClient::isAuthenticated();
    if (!authed && now - OtaUpdater::finishedAtMs() < OTA_RESULT_MAX_WAIT_MS) return;
    bool ok = false;
    String error;
    OtaUpdater::takeResult(ok, error);
    if (authed) LunaWsClient::sendOtaResult(ok, error.c_str());
    if (ok) rebootAtMs = now + OTA_REBOOT_DELAY_MS;
    lastSentPct = -1;
    return;
  }

  if (!OtaUpdater::active() || rebootAtMs != 0) {
    lastSentPct = -1;
    return;
  }
  const int pct = OtaUpdater::progress();
  if (pct - lastSentPct >= OTA_PROGRESS_STEP_PCT || now - lastSentMs >= OTA_PROGRESS_HEARTBEAT_MS) {
    if (LunaWsClient::sendOtaProgress(pct)) {
      lastSentPct = pct;
      lastSentMs = now;
    }
  }
}

static uint32_t responseBytes = 0;
static volatile bool waitingForPlaybackDrain = false;

// Instrumentacao do playback (permanente). Sem isto nao ha como distinguir,
// pelo log, "servidor entregando abaixo de tempo real" de "Wi-Fi ruim" de
// "resampler ruim": o sintoma audivel dos tres e o mesmo buraco no meio da
// fala. Contados so em RESPONDING - silencio fora dele e o comportamento
// correto do playbackTask ocioso, nao um defeito.
static volatile uint32_t playbackUnderruns = 0;
static volatile uint32_t playbackSilenceMs = 0;

// Instrumentacao de latencia por turno (permanente, mesmo criterio do bloco
// acima). O satelite era o unico cliente impossivel de medir: o luna-desktop
// ja loga speaking_start -> primeiro audio_response, e aqui nao havia marco
// nenhum — o cliente lento era justamente o que nao dava numero. Os cinco
// instantes abaixo cobrem o turno inteiro, e sao os DELTAS entre eles que
// separam "modelo lento" de "rede ruim" de "gate do prebuffer segurando".
//
// Todos em millis(), com 0 = "nao aconteceu neste turno" (por isso nenhum
// delta e calculado a partir de um zero — ver deltaMs).
static volatile uint32_t turnWakeAtMs = 0;
static volatile uint32_t turnFirstTxAtMs = 0;
static volatile uint32_t turnSpeakingStartAtMs = 0;
static volatile uint32_t turnFirstAudioAtMs = 0;
static volatile uint32_t turnGateOpenAtMs = 0;

// O playbackTask levanta esta bandeira, o loop() imprime. Nao e capricho de
// estilo: Serial aqui e o USB CDC nativo (HWCDC), e um write bloqueia quando
// nao ha host lendo o monitor. Bloquear a task que alimenta o I2S produziria
// exatamente o buraco audivel que esta instrumentacao existe para medir.
static volatile bool turnLatencyPending = false;

static void resetTurnLatency() {
  turnWakeAtMs = 0;
  turnFirstTxAtMs = 0;
  turnSpeakingStartAtMs = 0;
  turnFirstAudioAtMs = 0;
  turnGateOpenAtMs = 0;
}

// -1 = marco ausente. Distinguir isso de "0 ms" importa: um zero silencioso
// numa linha de latencia e indistinguivel de uma medicao instantanea.
static int32_t deltaMs(uint32_t from, uint32_t to) {
  if (from == 0 || to == 0) return -1;
  return (int32_t)(to - from);
}

static const char *fmtDelta(char *buf, size_t n, int32_t ms) {
  if (ms < 0) snprintf(buf, n, "-");
  else snprintf(buf, n, "%ld", (long)ms);
  return buf;
}

// Uma linha por resposta, no momento em que o audio fica audivel. Como ler:
//   wake->tx          voce falando "Hey Luna" + a deteccao fechar (nao e defeito)
//   tx->speaking_start voce falando o comando + o endpointing do provider
//   speaking_start->audio1  o modelo pensando — o mesmo numero que o desktop loga
//   audio1->gate      custo local do prebuffer (esperado: dezenas de ms)
static void logTurnLatency() {
  char a[12], b[12], c[12], d[12], e[12];
  Serial.printf("[lat] wake->tx=%s tx->speaking_start=%s speaking_start->audio1=%s "
                "audio1->gate=%s wake->gate=%s (ms)\n",
                fmtDelta(a, sizeof(a), deltaMs(turnWakeAtMs, turnFirstTxAtMs)),
                fmtDelta(b, sizeof(b), deltaMs(turnFirstTxAtMs, turnSpeakingStartAtMs)),
                fmtDelta(c, sizeof(c), deltaMs(turnSpeakingStartAtMs, turnFirstAudioAtMs)),
                fmtDelta(d, sizeof(d), deltaMs(turnFirstAudioAtMs, turnGateOpenAtMs)),
                fmtDelta(e, sizeof(e), deltaMs(turnWakeAtMs, turnGateOpenAtMs)));
}

// Gate do prebuffer. Comeca aberto: fora de uma resposta (bipe de wake, tom de
// boot) nao ha o que acumular, e um gate fechado por default engoliria esses
// sons. So onSpeakingStart o fecha.
static volatile bool playbackArmed = true;
static volatile bool playbackFlushRequest = false;
static volatile uint32_t prebufferDeadlineMs = 0;

static void onSpeakingStart() {
  // AEC: para de transmitir e descarta o backlog de captura (evita eco).
  StateMachine::onSpeakingStart();
  turnSpeakingStartAtMs = millis();
#if WAKE_CLIP_UPLOAD
  if (clipTurnOpen) clipResponded = true;
#endif
  if (txQueue) xQueueReset(txQueue);
  responseBytes = 0;
  playbackUnderruns = 0;
  playbackSilenceMs = 0;
  waitingForPlaybackDrain = false; // nova resposta supera a espera da anterior

  // Descarta a cauda da resposta ANTERIOR. Sem isto, uma resposta abortada
  // (watchdog do servidor, erro do provider) deixava audio velho no buffer e
  // ele tocava colado no inicio da resposta nova.
  //
  // Pedido, e nao xStreamBufferReset() direto: o reset falha (pdFAIL) se
  // houver task bloqueada no buffer, e o playbackTask fica bloqueado no
  // Receive quase o tempo todo. Chamado daqui (contexto do loop()) falharia
  // silenciosamente na maior parte das vezes; quem executa e o proprio
  // playbackTask, onde por definicao nao esta bloqueado.
  playbackFlushRequest = true;
  // Deadline gravado ANTES de fechar o gate: playbackArmed e
  // prebufferDeadlineMs sao duas escritas volatile separadas, sem secao
  // critica com o playbackTask. Se ele ler o gate exatamente entre as duas,
  // a ordem inversa faria o deadline ainda ser o do turno anterior (ja
  // vencido), abrindo o gate na hora e pulando o prebuffer do turno novo.
  // Nesta ordem, o pior caso e o oposto: o gate ainda aberto por mais uma
  // iteracao, inofensivo.
  prebufferDeadlineMs = millis() + PLAYBACK_PREBUFFER_MAX_WAIT_MS;
  playbackArmed = false;
  Serial.println("[luna] respondendo (captura suspensa)");
}

static void onSpeakingEnd() {
  // Não chama StateMachine::onSpeakingEnd() ainda: esse evento é "o modelo
  // terminou de gerar", que chega em rajada — o servidor despeja >100KB de
  // áudio em ~1s, muito mais rápido que os ~16KB/s em que o playbackTask
  // realmente reproduz. Numa resposta longa, o turno server-side acaba
  // segundos antes do alto-falante. Se a captura voltasse aqui, o
  // microfone pegaria a própria resposta ainda tocando — eco reenviado ao
  // modelo, virando um loop. loop() só libera a retomada quando o buffer de
  // playback (PSRAM) realmente esvaziar.
  waitingForPlaybackDrain = true;
  // A resposta acabou: o que estiver no buffer e tudo o que havera. Se for
  // menor que o prebuffer, o gate nunca abriria sozinho pelo nivel.
  playbackArmed = true;
  Serial.printf(
      "[luna] fim da resposta (%u bytes, underruns=%u, silencio=%ums) — aguardando playback esvaziar\n",
      (unsigned)responseBytes, (unsigned)playbackUnderruns, (unsigned)playbackSilenceMs);
}

static void onAudioResponse(const uint8_t *pcm, size_t len) {
  // Rearma o teto do RESPONDING_TIMEOUT_MS a cada chunk: sem isto, uma
  // resposta mais longa que o teto (contado desde o speaking_start) era
  // cortada no meio mesmo com áudio ainda chegando do servidor.
  StateMachine::noteResponseAudio();
  if (turnFirstAudioAtMs == 0) turnFirstAudioAtMs = millis();

  responseBytes += len;
  if (!playbackBuffer) return;

  const size_t sent = xStreamBufferSend(playbackBuffer, pcm, len, 0);
  if (sent < len) {
    Serial.printf("[audio] buffer de playback cheio: %u bytes descartados\n",
                  (unsigned)(len - sent));
  }
}

// ============================================================================
// Tasks
// ============================================================================
// Pré-buffer circular dos últimos WAKE_PREROLL_MS de captura, na PSRAM.
// Só o captureTask mexe nele — não precisa de lock.
static AudioChunk *preroll = nullptr;
static size_t prerollHead = 0;  // próxima posição a escrever
static size_t prerollCount = 0; // quantos chunks válidos

static void prerollPush(const AudioChunk &chunk) {
  if (!preroll) return;
  preroll[prerollHead] = chunk;
  prerollHead = (prerollHead + 1) % WAKE_PREROLL_CHUNKS;
  if (prerollCount < WAKE_PREROLL_CHUNKS) prerollCount++;
}

// Despeja o pré-buffer na fila de envio, do mais antigo para o mais novo.
static void prerollFlush() {
  if (!preroll || prerollCount == 0) return;
  size_t idx = (prerollHead + WAKE_PREROLL_CHUNKS - prerollCount) % WAKE_PREROLL_CHUNKS;
  for (size_t i = 0; i < prerollCount; i++) {
    xQueueSend(txQueue, &preroll[idx], 0);
    idx = (idx + 1) % WAKE_PREROLL_CHUNKS;
  }
  prerollCount = 0;
}

#if WAKE_CLIP_UPLOAD
static void clipRingPush(const AudioChunk &chunk) {
  if (!clipRing) return;
  clipRing[clipRingHead] = chunk;
  clipRingHead = (clipRingHead + 1) % WAKE_CLIP_CHUNKS;
  if (clipRingCount < WAKE_CLIP_CHUNKS) clipRingCount++;
}

// Congela o ring no clipPending. Chamado pelo captureTask na borda do wake.
// Se o clipe anterior ainda não subiu (servidor fora), este é descartado: o
// anterior já tem a posse do buffer e não há como copiar sem lock.
static void clipSnapshot() {
  if (!clipRing || !clipPending || clipRingCount == 0) return;
  if (clipState != CLIP_FREE) {
    // Sem Serial aqui (task de tempo real): o loop() loga e fecha o turno do
    // clipe antigo, para o speaking_start deste turno novo não rotulá-lo.
    clipDropped = true;
    return;
  }
  size_t idx = (clipRingHead + WAKE_CLIP_CHUNKS - clipRingCount) % WAKE_CLIP_CHUNKS;
  for (size_t i = 0; i < clipRingCount; i++) {
    clipPending[i] = clipRing[idx];
    idx = (idx + 1) % WAKE_CLIP_CHUNKS;
  }
  clipPendingCount = clipRingCount;
  clipRingCount = 0;
  clipId = millis();
  clipProb = WakeWord::detectionProbability();
  clipNextPart = 0;
  clipResponded = false;
  clipTurnOpen = true;
  __sync_synchronize(); // os campos acima ficam visíveis antes do READY
  clipState = CLIP_READY;
}

// Sobe o clipe pendente aos poucos, só com o turno encerrado (IDLE_LISTENING):
// assim nunca disputa a socket com o áudio do turno. Chamado do loop().
static void pumpWakeClip() {
  static uint32_t idleSinceMs = 0;
  if (clipDropped) {
    clipDropped = false;
    clipTurnOpen = false;
    Serial.println("[wake] clipe anterior ainda não enviado — este disparo fica sem clipe");
  }
  if (clipState != CLIP_READY) return;

  const bool idle = StateMachine::current() == StateMachine::State::IDLE_LISTENING;
  if (!idle || !LunaWsClient::isAuthenticated()) {
    // Turno novo ou conexão caída no meio do envio: recomeça da parte 0 depois.
    // Retomar do meio arriscaria o servidor já ter descartado o começo por
    // timeout (um turno longo passa dos 60 s dele) e o clipe sumir calado.
    idleSinceMs = 0;
    clipNextPart = 0;
    return;
  }
  // Espera a sala acalmar: um speaking_start atrasado (janela pós-wake fechada
  // por silêncio antes da resposta) ainda marca este clipe como respondido.
  const uint32_t now = millis();
  if (idleSinceMs == 0) idleSinceMs = now;
  if (now - idleSinceMs < WAKE_CLIP_SEND_DELAY_MS) return;

  // Mesmo orçamento do dreno da txQueue: sendBIN pode bloquear com Wi-Fi ruim,
  // e o loop() precisa voltar a ws.loop()/WifiManager::loop() logo.
  const uint32_t deadline = now + 15;
  for (int i = 0; i < WAKE_CLIP_FRAMES_PER_LOOP && clipNextPart < clipPendingCount &&
                  (int32_t)(millis() - deadline) < 0 &&
                  StateMachine::current() == StateMachine::State::IDLE_LISTENING;
       i++) {
    const AudioChunk &c = clipPending[clipNextPart];
    if (!LunaWsClient::sendWakeClipPart(clipId, clipNextPart, (uint16_t)clipPendingCount,
                                        clipProb, clipResponded, (const uint8_t *)c.samples,
                                        (size_t)c.count * sizeof(int16_t))) {
      clipNextPart = 0;
      return;
    }
    clipNextPart++;
  }
  if (clipNextPart >= clipPendingCount) {
    Serial.printf("[wake] clipe %lu enviado (%u ms, p=%.3f, %s)\n", (unsigned long)clipId,
                  (unsigned)(clipPendingCount * 20), clipProb,
                  clipResponded ? "com resposta" : "sem resposta");
    clipTurnOpen = false;
    clipState = CLIP_FREE;
  }
}
#endif

static void captureTask(void *) {
  AudioChunk chunk;
  bool wasStreaming = false;
#if WAKE_CLIP_UPLOAD
  bool wasDetecting = false;
#endif

  for (;;) {
    chunk.count = AudioCapture::readChunk(chunk.samples); // bloqueia ~20ms
    if (chunk.count == 0) continue;

    // OTA em andamento: o I2S continua sendo lido (senão o DMA transborda),
    // mas nada vai para o detector nem para a rede — wake word desligada.
    if (OtaUpdater::active()) {
      wasStreaming = false;
      prerollCount = 0;
      continue;
    }

    // Alimenta a janela de escuta pós-wake com a energia do chunk (fecha por
    // silêncio se o servidor não responder).
    StateMachine::noteCapturePeak(AudioCapture::lastPeak());

    // O detector precisa do áudio mesmo (e principalmente) quando nada está
    // sendo transmitido — é justamente esse o estado de escuta passiva.
    const bool detecting = wakeBuffer && StateMachine::shouldDetectWake();
    if (detecting) {
      // Sem espera: se o wakeTask atrasou, é melhor perder um chunk de detecção
      // do que segurar o I2S e furar o tempo real da captura.
      xStreamBufferSend(wakeBuffer, chunk.samples, (size_t)chunk.count * sizeof(int16_t), 0);
    }
#if WAKE_CLIP_UPLOAD
    // O ring vê exatamente o áudio do detector. Zerado ao voltar à escuta, senão
    // um wake logo depois de uma resposta levaria áudio de antes do turno.
    if (detecting && !wasDetecting) clipRingCount = 0;
    if (detecting) clipRingPush(chunk);
    wasDetecting = detecting;
#endif

    const bool streaming = StateMachine::shouldStream();
    if (streaming && !wasStreaming) {
      if (StateMachine::takeFollowUpEntry()) {
        // Janela de continuação: o pré-buffer foi enchido durante RESPONDING e
        // contém o fim da própria resposta saindo do alto-falante. Mandá-lo
        // seria eco para o VAD do provider — descarta.
        prerollCount = 0;
      } else {
        // Acabou de acordar: manda primeiro o que já estava no pré-buffer, senão
        // o provider recebe o comando sem o começo.
        prerollFlush();
#if WAKE_CLIP_UPLOAD
        // Só em wake de verdade: em open-mic o ring nunca enche e isto é no-op.
        clipSnapshot();
#endif
      }
    }
    wasStreaming = streaming;

    if (streaming) {
      xQueueSend(txQueue, &chunk, 0); // descarta se a fila encher
    } else {
      prerollPush(chunk);
    }
  }
}

// Empurra o bipe de confirmação pelo caminho normal de playback. Escrever no
// I2S1 daqui disputaria o barramento com o playbackTask.
static void queueWakeChirp() {
  if (!playbackBuffer) return;
  static int16_t chirp[SAMPLE_RATE * WAKE_CHIRP_MS / 1000];
  const size_t n = AudioPlayback::renderTone(chirp, sizeof(chirp) / sizeof(chirp[0]),
                                             WAKE_CHIRP_FREQ_HZ, WAKE_CHIRP_MS);
  xStreamBufferSend(playbackBuffer, chirp, n * sizeof(int16_t), 0);
}

// Mesmo caminho seguro do bipe de wake: playTone escreveria direto no I2S1 a
// partir do loop() (core 1), disputando o barramento com o playbackTask (core
// 0) - o contrato documentado em AudioPlayback.h proibe exatamente isso.
static void queueOfflineTone() {
  if (!playbackBuffer) return;
  static int16_t tone[SAMPLE_RATE * 150 / 1000];
  const size_t n =
      AudioPlayback::renderTone(tone, sizeof(tone) / sizeof(tone[0]), 880, 150);
  xStreamBufferSend(playbackBuffer, tone, n * sizeof(int16_t), 0);
}

static void wakeTask(void *) {
  static int16_t buf[CHUNK_SAMPLES];
  bool wasDetecting = false;

  for (;;) {
    // O rearme mora aqui, e não no loop principal, porque só esta task toca no
    // estado do detector — assim não há corrida com o feed().
    const bool detecting = StateMachine::shouldDetectWake();
    if (detecting && !wasDetecting) {
      // Voltou à escuta passiva: descarta o áudio parado no buffer e zera a
      // média móvel. Sem isso as probabilidades do turno anterior sobrevivem e
      // a Luna acorda sozinha logo depois de terminar de falar.
      xStreamBufferReset(wakeBuffer);
      WakeWord::rearm();
    }
    wasDetecting = detecting;

    const size_t n = xStreamBufferReceive(wakeBuffer, buf, sizeof(buf), pdMS_TO_TICKS(100));
    if (n >= sizeof(int16_t)) {
      WakeWord::feed(buf, n / sizeof(int16_t));
    }

    if (WakeWord::takeDetection()) {
      StateMachine::onWakeWord();
      // Zera antes de marcar: o turno anterior pode ter terminado sem resposta
      // (janela de escuta fechada por silencio), e marcos velhos produziriam
      // deltas sem sentido na linha do turno novo.
      resetTurnLatency();
      turnWakeAtMs = millis();
      queueWakeChirp();
      Serial.println("[luna] wake word — capturando");
    }
  }
}

static void playbackTask(void *) {
  uint8_t buf[PLAYBACK_BLOCK_BYTES];
  for (;;) {
    if (playbackFlushRequest) {
      // Contexto seguro para o reset: esta task nao esta bloqueada no buffer.
      playbackFlushRequest = false;
      xStreamBufferReset(playbackBuffer);
    }

    // Gate do prebuffer: alimenta o I2S com silencio SEM consumir o buffer ate
    // haver cushion. Tres escapes, todos necessarios: nivel atingido (caso
    // normal), deadline (rede ruim) e fim da resposta (cauda mais curta que o
    // prebuffer).
    if (!playbackArmed) {
      if (xStreamBufferBytesAvailable(playbackBuffer) >= PLAYBACK_PREBUFFER_BYTES ||
          (int32_t)(millis() - prebufferDeadlineMs) >= 0 || waitingForPlaybackDrain) {
        // Este e o instante em que a resposta fica audivel — o unico fim de
        // linha honesto para o orcamento do turno. So o onSpeakingStart fecha
        // o gate, entao isto roda exatamente uma vez por resposta.
        turnGateOpenAtMs = millis();
        turnLatencyPending = true;
        playbackArmed = true;
      } else {
        memset(buf, 0, sizeof(buf));
        AudioPlayback::write(buf, sizeof(buf));
        continue;
      }
    }

    size_t n = xStreamBufferReceive(playbackBuffer, buf, sizeof(buf), pdMS_TO_TICKS(20));
    if (n == 0) {
      // Em RESPONDING isto e o buffer ter secado no meio de uma resposta: o
      // buraco que o usuario ouve. Contar aqui e o que torna o defeito
      // mensuravel em vez de subjetivo. Fora de RESPONDING e so ociosidade.
      if (StateMachine::current() == StateMachine::State::RESPONDING) {
        playbackUnderruns = playbackUnderruns + 1;
        playbackSilenceMs = playbackSilenceMs + PLAYBACK_BLOCK_MS;
      }
      // Sem áudio de resposta: envia SILÊNCIO ao amplificador para o DMA
      // não repetir lixo (ruído branco) enquanto ocioso.
      memset(buf, 0, sizeof(buf));
      n = sizeof(buf);
    }
    AudioPlayback::write(buf, n);
  }
}

// ============================================================================
// Indicador visual
// ============================================================================
// O LED responde a três donos que não se enxergam (Wi-Fi, WebSocket e FSM), por
// isso a decisão mora aqui e não dentro da FSM. Ordem de prioridade: uma falha
// de conectividade esconde o estado da conversa, porque nesse caso o estado da
// conversa não significa mais nada — em IDLE_LISTENING sem servidor a wake word
// dispara e o áudio não vai a lugar nenhum.
static void updateStatusLed() {
  StatusLed::Ui ui;

  // OTA acima de tudo: mesmo com o Wi-Fi caindo no meio, o aviso que importa é
  // "atualizando, não desligue".
  if (OtaUpdater::active()) {
    ui = StatusLed::Ui::UPDATING;
  } else if (!WifiManager::isConnected()) {
    ui = StatusLed::Ui::NO_WIFI;
  } else if (!LunaWsClient::isAuthenticated()) {
    ui = StatusLed::Ui::NO_SERVER;
  } else {
    switch (StateMachine::current()) {
    case StateMachine::State::ACTIVE_STREAMING:
      if (!StateMachine::wakeWordAvailable()) {
        // Open-mic: ACTIVE_STREAMING é permanente, então verde fixo mentiria
        // dizendo "estou te ouvindo agora" o tempo todo.
        ui = StatusLed::Ui::DEGRADED;
      } else if (StateMachine::awaitingFollowUp()) {
        // Janela de continuação: o silêncio aqui é a espera pela réplica, não
        // o modelo pensando — msSinceVoice() pintaria THINKING logo abaixo.
        ui = StatusLed::Ui::LISTENING;
      } else if (StateMachine::msSinceVoice() >= LED_THINKING_AFTER_MS) {
        ui = StatusLed::Ui::THINKING;
      } else {
        ui = StatusLed::Ui::LISTENING;
      }
      break;
    case StateMachine::State::RESPONDING:
      ui = StatusLed::Ui::SPEAKING;
      break;
    case StateMachine::State::IDLE_LISTENING:
    default:
      ui = StatusLed::Ui::IDLE;
      break;
    }
  }

  StatusLed::set(ui);
  StatusLed::update();
}

// ============================================================================
// Setup / Loop
// ============================================================================
void setup() {
  // Serial é o USB CDC nativo (HWCDC). Com o cabo num PC SEM monitor aberto, o
  // host enumera mas não lê: cada write esperava 100 ms por bloco, até 20
  // vezes (~2 s por printf). O loop() parava segundos a cada log e o WebSocket
  // não era atendido — config_ack, device_info e alarmes chegavam com 5-10 s de
  // atraso, e tudo "funcionava" assim que alguém abria o monitor. Sem timeout,
  // o log é descartado quando ninguém lê; o buffer maior segura as rajadas
  // (boot, wake stats) com o monitor aberto.
  Serial.setTxBufferSize(4096);
#if ARDUINO_USB_CDC_ON_BOOT
  Serial.setTxTimeoutMs(0); // só existe no HWCDC; na UART0 (ESP32 clássico) não bloqueia
#endif
  Serial.begin(115200);
  // USB Serial/JTAG (HWCDC): o USB reenumera no boot e o monitor leva um instante
  // para reconectar. Sem esta espera, o banner e os primeiros logs se perdem.
  delay(1200);
  Serial.printf("\n=== Luna — Satélite %s (Épico 2) ===\n", CONFIG_IDF_TARGET);
  Serial.printf("Firmware: %s+%s\n", FW_VERSION, FW_BUILD);
  Serial.printf("PSRAM: %s\n", psramFound() ? "detectada" : "AUSENTE");
  Serial.printf("Boot anterior: %s\n", resetReasonStr(esp_reset_reason()));

  StatusLed::begin();
  OtaUpdater::beginBoot();
  ConfigStore::begin({WIFI_SSID, WIFI_PASS, LUNA_HOST, (uint16_t)LUNA_PORT, ROOM_ID,
                      WS_AUTH_SECRET, LUNA_FORCE_PROVISION != 0});

  if (!AudioCapture::begin()) Serial.println("[erro] AudioCapture I2S0 falhou");
  if (!AudioPlayback::begin()) Serial.println("[erro] AudioPlayback I2S1 falhou");

  // Bipe de inicialização: sinaliza "firmware vivo" e valida o caminho de saída
  // (I2S TX -> amplificador -> speaker) com um seno limpo. Se sair ruído ou nada,
  // o problema é físico, não dos dados que chegam pela rede.
  AudioPlayback::playTone(880, 200);

  txQueue = xQueueCreate(TX_QUEUE_DEPTH, sizeof(AudioChunk));

  // Buffer de reprodução na PSRAM (grande demais para a RAM interna).
  static StaticStreamBuffer_t playbackBufferStruct;
  uint8_t *playbackStorage =
      (uint8_t *)heap_caps_malloc(PLAYBACK_BUFFER_BYTES + 1, MALLOC_CAP_SPIRAM);
  if (playbackStorage) {
    playbackBuffer = xStreamBufferCreateStatic(PLAYBACK_BUFFER_BYTES,
                                               PLAYBACK_READ_TRIGGER_BYTES, playbackStorage,
                                               &playbackBufferStruct);
  } else {
    Serial.println("[erro] PSRAM indisponível — buffer de playback reduzido");
    playbackBuffer =
        xStreamBufferCreate(PLAYBACK_BUFFER_INTERNAL_BYTES, PLAYBACK_READ_TRIGGER_BYTES);
    if (!playbackBuffer) {
      playbackBuffer = xStreamBufferCreate(PLAYBACK_BUFFER_MIN_BYTES, PLAYBACK_READ_TRIGGER_BYTES);
    }
  }

  // Pré-buffer de captura na PSRAM: a RAM interna fica reservada para as arenas
  // de inferência, onde a latência importa.
  preroll = (AudioChunk *)heap_caps_malloc(sizeof(AudioChunk) * WAKE_PREROLL_CHUNKS,
                                           MALLOC_CAP_SPIRAM);
  if (!preroll) {
    preroll = (AudioChunk *)malloc(sizeof(AudioChunk) * WAKE_PREROLL_CHUNKS);
  }

#if WAKE_CLIP_UPLOAD
  // Só na PSRAM: ~128 KB não cabem na RAM interna sem roubar as arenas. Sem
  // PSRAM a coleta fica desligada e o resto segue normal.
  clipRing = (AudioChunk *)heap_caps_malloc(sizeof(AudioChunk) * WAKE_CLIP_CHUNKS,
                                            MALLOC_CAP_SPIRAM);
  clipPending = (AudioChunk *)heap_caps_malloc(sizeof(AudioChunk) * WAKE_CLIP_CHUNKS,
                                               MALLOC_CAP_SPIRAM);
  if (!clipRing || !clipPending) {
    Serial.println("[erro] PSRAM indisponível — coleta de clipes de wake desligada");
    if (clipRing) heap_caps_free(clipRing);
    if (clipPending) heap_caps_free(clipPending);
    clipRing = nullptr;
    clipPending = nullptr;
  }
#endif

#if WAKE_WORD_ENABLED
  wakeBuffer = xStreamBufferCreate(CHUNK_BYTES * 8, sizeof(int16_t));
  if (!wakeBuffer || !WakeWord::begin()) {
    // Sem detector o satélite não pode ficar mudo para sempre: cai no open-mic,
    // que é degradado mas utilizável, até alguém olhar o log.
    Serial.println("[erro] WakeWord::begin falhou — voltando ao open-mic");
    wakeBuffer = nullptr;
    StateMachine::setWakeWordAvailable(false);
  }
#else
  Serial.println("[luna] wake word desativada em config.h — open-mic");
#endif

  StateMachine::begin();

  LunaWsClient::onAuthOk(onAuthOk);
  LunaWsClient::onSpeakingStart(onSpeakingStart);
  LunaWsClient::onSpeakingEnd(onSpeakingEnd);
  LunaWsClient::onAudioResponse(onAudioResponse);

  LunaWsClient::onConfigBusy(configBusy);
  LunaWsClient::onOtaStart(onOtaStart);

  // As Strings do ConfigStore vivem até o fim do programa: o WifiManager guarda
  // só os ponteiros.
  if (ConfigStore::wifiSsid().length() == 0) {
    Serial.println("[erro] satélite não provisionado: sem Wi-Fi na NVS nem no secrets.h");
  } else {
    WifiManager::begin(ConfigStore::wifiSsid().c_str(), ConfigStore::wifiPass().c_str());
  }

  xTaskCreatePinnedToCore(captureTask, "capture", 4096, nullptr, 3, nullptr, 1);
  xTaskCreatePinnedToCore(playbackTask, "playback", 4096, nullptr, 3, nullptr, 0);

  // Inferência no core 0, com prioridade ABAIXO do playback: se a CPU apertar,
  // quem atrasa é a detecção, não o áudio que está tocando.
  if (wakeBuffer) {
    xTaskCreatePinnedToCore(wakeTask, "wake", 4096, nullptr, 2, &wakeTaskHandle, 0);
  }

  lastAuthedMs = millis();
}

void loop() {
  WifiManager::loop();

  // Inicia o WebSocket assim que o Wi-Fi conectar pela primeira vez.
  if (!wsStarted && WifiManager::isConnected()) {
    wsStarted = true; // tentado uma vez só: sem config, não adianta repetir
    const String &host = ConfigStore::lunaHost();
    const uint16_t port = ConfigStore::lunaPort();
    if (host.length() == 0 || port == 0 || ConfigStore::roomId().length() == 0 ||
        ConfigStore::authSecret().length() == 0) {
      Serial.println("[erro] satélite não provisionado: falta servidor, sala ou segredo — "
                     "grave um firmware com o secrets.h real (ver README)");
    } else {
      LunaWsClient::begin(host.c_str(), port, LUNA_WS_PATH, ConfigStore::roomId(),
                          WifiManager::deviceId(), ConfigStore::authSecret());
      wsClientRunning = true;
      Serial.printf("[luna] WS -> ws://%s:%u%s (sala %s)\n", host.c_str(), (unsigned)port,
                    LUNA_WS_PATH, ConfigStore::roomId().c_str());
    }
  }

  if (wsClientRunning) LunaWsClient::loop();

  // Prazo de validação de uma imagem nova (rollback) e o desfecho da OTA.
  OtaUpdater::loop();
  pumpOta();

  // Só entrega o "fim de resposta" à FSM quando o buffer de playback (PSRAM)
  // esvaziou de verdade — ver o porquê em onSpeakingEnd() acima. A partir daí
  // o AEC_RESUME_DELAY_MS de StateMachine cobre o resíduo de ~30ms que ainda
  // está na fila DMA do I2S mais um acomodo do ambiente.
  if (waitingForPlaybackDrain && playbackBuffer && xStreamBufferIsEmpty(playbackBuffer)) {
    waitingForPlaybackDrain = false;
    // Obrigatorio: sem isto o gate ficaria fechado depois de uma resposta e o
    // bipe de wake (queueWakeChirp) escreveria num buffer que ninguem le.
    playbackArmed = true;
    StateMachine::onSpeakingEnd();
  }

  // Orcamento do turno, impresso fora do playbackTask (ver turnLatencyPending).
  if (turnLatencyPending) {
    turnLatencyPending = false;
    logTurnLatency();
    resetTurnLatency();
  }

  StateMachine::update();

  // Janela de continuação: a primeira fala faz o papel do wake word para o
  // orçamento de latência do turno (wake->tx fica ~0, tx->speaking_start é a
  // réplica + o endpointing). Marcar na abertura da janela somaria ao turno o
  // tempo que o usuário levou para começar a responder.
  // Na abertura, zera os marcos do turno anterior mesmo que a borda de fala
  // nunca aconteça (réplica baixa que só o VAD do servidor pegou).
  static bool wasAwaitingFollowUp = false;
  const bool awaitingFollowUp = StateMachine::awaitingFollowUp();
  if (!wasAwaitingFollowUp && awaitingFollowUp) {
    resetTurnLatency();
  } else if (wasAwaitingFollowUp && !awaitingFollowUp &&
             StateMachine::current() == StateMachine::State::ACTIVE_STREAMING) {
    resetTurnLatency();
    turnWakeAtMs = millis();
  }
  wasAwaitingFollowUp = awaitingFollowUp;

  updateStatusLed();

  // Drena a fila de captura, mas com orçamento de tempo. Um `while` sem limite
  // aqui reintroduz um travamento pior que o que ele resolveu: sendAudioChunk()
  // chama ws.sendBIN(), que escreve na socket TCP e pode bloquear por bem mais
  // que os ~20ms de um chunk quando o Wi-Fi degrada (sem cair de vez). Com a
  // fila de profundidade TX_QUEUE_DEPTH cheia, isso é até 12 envios bloqueantes
  // em sequência sem devolver o controle — ws.loop()/WifiManager::loop() não
  // rodam, a queda de conexão não é percebida, e a Luna "trava": para de
  // responder à voz até a socket estourar timeout sozinha. O orçamento limita
  // o estrago a ~1 envio lento por iteração; o resto sai na próxima chamada de
  // loop(), que já roda de novo em menos de 2ms (delay(1) no fim do loop).
  AudioChunk out;
  const uint32_t drainDeadline = millis() + 15;
  while ((int32_t)(millis() - drainDeadline) < 0 &&
         xQueueReceive(txQueue, &out, 0) == pdTRUE) {
    // Marcado aqui, e nao no captureTask, porque o que interessa e quando o
    // audio entrou na socket — o tempo parado na txQueue faz parte do custo.
    // Guardado por turnWakeAtMs: no open-mic a transmissao e continua e nao
    // existe "primeiro chunk do turno" para medir.
    if (turnWakeAtMs != 0 && turnFirstTxAtMs == 0) turnFirstTxAtMs = millis();
    LunaWsClient::sendAudioChunk(seqCounter++, (const uint8_t *)out.samples,
                                 (size_t)out.count * sizeof(int16_t));
  }

#if WAKE_CLIP_UPLOAD
  // Depois da fila de captura: com o turno encerrado ela está vazia, mas a
  // ordem deixa explícito que áudio de turno tem prioridade. Durante a OTA a
  // banda é do download.
  if (!OtaUpdater::active()) pumpWakeClip();
#endif

  const uint32_t now = millis();

  // Keep-alive de aplicação.
  if (LunaWsClient::isAuthenticated() && now - lastPingMs >= PING_INTERVAL_MS) {
    LunaWsClient::sendPing();
    lastPingMs = now;
  }

  // Detecção de offline -> tom de aviso periódico no speaker.
  if (LunaWsClient::isAuthenticated()) {
    lastAuthedMs = now;
  } else if (now - lastAuthedMs > OFFLINE_WARN_MS && now - lastWarnMs > 10000) {
    Serial.println("[luna] servidor offline > 30s — tom de aviso");
    queueOfflineTone();
    lastWarnMs = now;
  }

  // Custo de manter a escuta ligada (critério de aceite do Épico 4).
  if (wakeTaskHandle && now - lastWakeStatsMs >= WAKE_STATS_INTERVAL_MS) {
    lastWakeStatsMs = now;
    Serial.printf("[wake] infer avg=%uus max=%uus load=%.1f%% p=%.2f | "
                  "heap_int=%u psram=%u stack_hwm=%u\n",
                  (unsigned)WakeWord::avgInferenceUs(), (unsigned)WakeWord::maxInferenceUs(),
                  WakeWord::cpuLoadPct(), WakeWord::lastProbability(),
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                  (unsigned)uxTaskGetStackHighWaterMark(wakeTaskHandle));
    char dbg[128];
    if (WakeWord::debugSnapshot(dbg, sizeof(dbg))) Serial.printf("[wake] %s\n", dbg);
    WakeWord::debugDumpFeatures();
    WakeWord::resetStats(); // média por janela, não desde o boot
  }

  delay(1); // cede CPU sem travar o ws.loop()
}
