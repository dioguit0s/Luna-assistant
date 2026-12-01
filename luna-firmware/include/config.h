#pragma once

// ============================================================================
// Luna — Configuração de hardware e áudio do satélite (Épico 2)
// Pinagem: ver docs/PINAGEM_EPICO_2.md
// ============================================================================

// O alvo vem do próprio SDK (sdkconfig.h), não de flag manual: não tem como o
// binário de uma placa sair com a pinagem da outra.
#include <sdkconfig.h>

#if CONFIG_IDF_TARGET_ESP32
// ============================================================================
// ESP32 clássico — DevKit V1 de 30 pinos (ESP-WROOM-32, sem PSRAM, flash 4MB)
// env `esp32dev` do platformio.ini. Ver docs/PINAGEM_EPICO_2.md seção 10.
// Evitados: strapping (0, 2, 5, 12, 15), flash (6–11), UART0 (1, 3).
// ============================================================================

// --- INMP441 (microfone I2S) — barramento I2S0 (RX) ---
#define MIC_SD 35  // SD  — D35 (só entrada: serve para dado, não para clock)
#define MIC_WS 33  // WS  — D33
#define MIC_SCK 32 // SCK — D32
// L/R do INMP441 ligado a GND => captura no canal ESQUERDO (mono)

// --- MAX98357A (amplificador I2S) — barramento I2S1 (TX) ---
#define SPK_DIN 25  // DIN  — D25
#define SPK_BCLK 26 // BCLK — D26
#define SPK_LRC 27  // LRC  — D27

// --- LED RGB indicador de estado (cátodo comum) ---
// Fileira de baixo, longe das linhas I2S. Mesmos resistores do satélite S3.
#define LED_R_PIN 18 // D18
#define LED_G_PIN 19 // D19
#define LED_B_PIN 21 // D21

#else
// ============================================================================
// ESP32-S3 N16R8 (DevKitC-1) — env `esp32-s3-devkitc-1`, satélite original
// ============================================================================

// --- INMP441 (microfone I2S) — barramento I2S0 (RX) ---
#define MIC_SD 12 // SD  (DOUT) — dado do microfone  (ESP32 <- INMP441) [movido de GPIO4]
#define MIC_WS 5  // WS  (LRCLK) — word select        (ESP32 -> INMP441)
#define MIC_SCK 6 // SCK (BCLK) — bit clock           (ESP32 -> INMP441)
// L/R do INMP441 ligado a GND => captura no canal ESQUERDO (mono)

// --- MAX98357A (amplificador I2S) — barramento I2S1 (TX) ---
#define SPK_DIN 7   // DIN — dado de áudio  (ESP32 -> MAX98357A)
#define SPK_BCLK 16 // BCLK — bit clock     (ESP32 -> MAX98357A) [movido de GPIO8: ruído]
#define SPK_LRC 17  // LRC (WS) — word select (ESP32 -> MAX98357A) [movido de GPIO9]

// --- LED RGB indicador de estado (cátodo comum) ---
// Ver docs/PINAGEM_EPICO_2.md seção 4. Montagem atual: 300Ω nos TRÊS canais.
#define LED_R_PIN 10
#define LED_G_PIN 13
#define LED_B_PIN 14
#endif

// PWM (LEDC). Frequência baixa de propósito: o GPIO13 é vizinho do GPIO12 (SD do
// microfone) no header, e quanto menos bordas por segundo menor o acoplamento na
// linha de dado do I2S. 2 kHz já fica bem acima do limiar de cintilação visível.
#define LED_PWM_FREQ_HZ 2000
#define LED_PWM_BITS 10
#define LED_MAX_DUTY ((1 << LED_PWM_BITS) - 1)

// Brilho global (0..100). Em 100 porque com 300Ω no verde e no azul esses dois
// canais já saem no limite do que conseguem: qualquer teto abaixo disso os apaga
// antes de domar o vermelho, que é o que de fato precisa ser contido. Quem
// contém o vermelho é o LED_GAIN_R abaixo. Baixar este valor faz sentido depois
// de trocar os resistores do G/B (ver comentário do ganho).
#define LED_BRIGHTNESS_PCT 100

// Ganho por canal (0..100), compensa Vf e resistor diferentes.
//
// Montagem atual — 300Ω nos três canais, rail de 3,3V:
//   R: Vf ~2,0V -> ~4,3 mA     G e B: Vf ~3,0V -> ~1,0 mA
// O vermelho puxa ~4x a corrente dos outros, então em duty igual ele domina e
// toda mistura sai rosa. Daí o ganho baixo só nele.
//
// RECOMENDADO trocar os resistores do verde e do azul para 100Ω (ou 68Ω). Não é
// só brilho: com 300Ω sobram ~0,3V acima do Vf, e nessa faixa a corrente é uma
// função quase vertical do Vf — a variação normal entre peças muda o brilho em
// 3x, e o VOH do pino sob carga come parte dessa folga. É calibração que não
// para em pé. Com 100Ω no G/B, use LED_BRIGHTNESS_PCT 55 e LED_GAIN_R 45.
//
// Em qualquer um dos casos, o ajuste fino é OLHANDO o LED: suba/desça
// LED_GAIN_R até o branco do BOOTING (todos os canais no máximo) sair neutro.
#define LED_GAIN_R 30
#define LED_GAIN_G 100
#define LED_GAIN_B 100

// Paleta sem verde. Com 300Ω no canal verde não sobra tensão acima do Vf e ele
// simplesmente não acende — verificado no hardware: LISTENING (verde puro)
// aparecia como LED APAGADO, e o âmbar de THINKING saía vermelho puro. Isso não
// tem correção por software: duty de PWM não cria tensão direta.
//
// Com 1 ligado, a paleta usa só vermelho, azul e a mistura dos dois, e passa a
// distinguir os estados principalmente pelo PADRÃO (sólido / respirando /
// piscando) em vez da cor. Voltar para 0 depois de trocar os resistores do verde
// e do azul para 100Ω — a paleta de oito cores é melhor quando o verde existe.
#define LED_NO_GREEN_PALETTE 1

// Brilho do repouso (0..100), aplicado sobre o azul de IDLE. Único estado que
// fica aceso indefinidamente, inclusive de madrugada num quarto — por isso tem
// knob próprio em vez de sair embutido na cor. Se depois de trocar os
// resistores do G/B o repouso ficar incomodando, é aqui que se mexe.
#define LED_IDLE_BRIGHTNESS_PCT 70

// "Pensando" é inferido localmente: em ACTIVE_STREAMING, este tanto de tempo sem
// fala significa que a pergunta acabou e estamos esperando o servidor. Não existe
// estado equivalente na FSM nem no protocolo — é só dica visual, o áudio continua
// sendo transmitido normalmente. Deve ficar bem abaixo de WAKE_LISTEN_SILENCE_MS,
// que é quem de fato fecha a janela de escuta.
//
// 700ms era curto demais na prática: a pausa natural entre "Hey Luna" e o
// comando já bastava para o LED sair do verde, ou seja, ele anunciava "pensando"
// enquanto ainda esperava VOCÊ falar. 1200ms tolera essa pausa e a do meio de
// frase, que é o mesmo fenômeno que levou WAKE_LISTEN_SILENCE_MS a 5000.
#define LED_THINKING_AFTER_MS 1200

// Botão físico reservado (não usado nesta rodada — open-mic): GPIO2 no S3,
// GPIO23 (D23) no ESP32 clássico.

// --- Parâmetros de áudio (devem casar com o protocolo do servidor) ---
#define SAMPLE_RATE 16000  // 16 kHz
#define CHUNK_SAMPLES 320  // 20 ms @ 16 kHz
#define CHUNK_BYTES (CHUNK_SAMPLES * 2) // 640 bytes de PCM16 mono

// Conversão INMP441 (32-bit no barramento) -> PCM16.
// Deslocamento à direita aplicado a cada amostra bruta. Ajuste na Fase A:
// valor MAIOR => mais baixo/limpo; MENOR => mais alto (risco de clipping).
#define MIC_SAMPLE_SHIFT 14

// --- Buffers / filas ---
// Profundidade dimensionada para absorver o despejo do pré-buffer no wake
// (WAKE_PREROLL_CHUNKS de uma vez) sem descartar os chunks que chegam em seguida.
#define TX_QUEUE_DEPTH 24          // chunks de captura aguardando envio
// Reprodução: o Gemini despeja a resposta em rajada (>100 KB em ~1s), muito mais
// rápido que o tempo real (16 KB/s). Buffer grande na PSRAM absorve a rajada.
#define PLAYBACK_BUFFER_BYTES (512 * 1024) // ~16 s @ 16k, alocado na PSRAM
// Sem PSRAM (ESP32 clássico) o buffer sai da RAM interna: tenta este tamanho
// (~2 s) e, se o heap não tiver, cai para PLAYBACK_BUFFER_MIN_BYTES. Rajadas
// maiores que o buffer picotam o áudio (ver docs/PINAGEM_EPICO_2.md seção 9).
#define PLAYBACK_BUFFER_INTERNAL_BYTES (64 * 1024)
#define PLAYBACK_BUFFER_MIN_BYTES 24576

// Bloco que o playbackTask entrega ao I2S por iteracao, e sua duracao. Um
// bloco de silencio injetado por falta de audio custa exatamente isto de
// buraco audivel - e a unidade em que playbackSilenceMs conta.
#define PLAYBACK_BLOCK_BYTES 512 // 256 amostras
#define PLAYBACK_BLOCK_MS (PLAYBACK_BLOCK_BYTES / 2 * 1000 / SAMPLE_RATE)

// Prebuffer: quanto audio precisa estar acumulado na PSRAM antes de o
// playbackTask comecar a entregar uma resposta ao I2S. Sem cushion nenhum, o
// buffer vive perto de zero e qualquer jitter de rede seca o alto-falante no
// meio da fala. Fica ABAIXO do AUDIO_PACING_LEAD_MS do servidor (250ms) para
// que a rajada inicial do pacing ja o satisfaca: o custo em latencia
// percebida e ~0, nao 128ms.
#define PLAYBACK_PREBUFFER_BYTES 4096 // 2048 amostras = 128 ms @16k

// Escape do gate: uma resposta mais curta que o prebuffer, ou uma rede muito
// ruim, nao pode ficar presa esperando bytes que nunca virao.
#define PLAYBACK_PREBUFFER_MAX_WAIT_MS 400

// Trigger level do StreamBuffer de playback. Com 1 (o valor antigo) o Receive
// voltava com qualquer byte disponivel, drenando o buffer continuamente e
// impedindo qualquer acumulo. Um bloco inteiro por leitura reduz wakeups e
// leituras parciais; o timeout do Receive continua garantindo que a cauda da
// resposta saia mesmo sem completar um bloco.
#define PLAYBACK_READ_TRIGGER_BYTES PLAYBACK_BLOCK_BYTES

// --- Wake word local ("Hey Luna") ---
// Detecção roda no ESP32-S3 via microWakeWord (TFLite-micro). Enquanto não houver
// wake word, o microfone continua aberto LOCALMENTE mas nada sai pela rede.
// Ver src/wake/WakeWord.h e models/README.md.
#define WAKE_WORD_ENABLED 1 // 0 = volta ao open-mic (transmite sempre)

// Frase da wake word gravada no header src/wake/models/hey_luna_model_data.h.
// EM TESTE NO SATÉLITE: hey_luna_ptbr_v2 (retreinado do zero em 2026-10-27, ver
// wake-training/ e models/hey_luna_ptbr_v2.json; mixednet idêntico ao okay_nabu).
// Mesmos positivos do hey_luna_ptbr ("hey luna" real do usuário + vozes pt-BR),
// mais fala pt-BR (FLEURS) e frases confundíveis sintéticas como negativo. Em
// áudio fora do treino, acerta o mesmo que o hey_luna_ptbr (13/14 no hold-out
// real, 11/11 no mic do desktop) com 1,1 falso/hora em fala pt-BR contra 12,6
// — mas ainda não foi medido no INMP441. Se não disparar bem aqui, os
// fallbacks são o hey_luna_ptbr (modelo anterior) e o "Okay Nabu" — ver
// models/README.md e docs/adr/003. Reverter: regerar o header a partir de
// models/hey_luna_ptbr.tflite (cutoff 0.99) ou okay_nabu.tflite
// (WAKE_PHRASE "Okay Nabu", cutoff 0.90).
#define WAKE_PHRASE "Hey Luna"

// Constantes do manifesto do modelo em uso — trocar o modelo exige revisar.
// Cutoff do hey_luna_ptbr_v2: 0.85 é o maior que mantém 13/14 no hold-out e
// 11/11 no hey-luna.wav (0.84 e 0.86 medem igual; 0.88 já perde um, 0.99 fica
// em 9/11) — NÃO é a escala do hey_luna_ptbr (0.99). Ainda precisa calibrar
// pelo raw_max no INMP441 (WAKE_DEBUG), igual foi feito para o okay_nabu
// (manifesto dizia 0.97, o hardware real pediu 0.90).
#define WAKE_PROB_CUTOFF 0.85f    // média da janela deslizante que dispara
#define WAKE_SLIDING_WINDOW 5     // nº de probabilidades na média móvel
#define WAKE_FEATURE_STEP_MS 10   // stride entre features (160 amostras @16k)
// Manifesto diz 30000, mas na prática o AllocateTensors usa ~30604 — com folga
// para não cair no realoc dobrado (que pede 30k+60k de pico) no boot.
#define WAKE_ARENA_BYTES 34000

// Janela de 30ms que o preprocessador consome por feature (480 amostras @16k).
#define WAKE_WINDOW_SAMPLES 480
#define WAKE_FEATURE_SIZE 40 // features int8 por slice
#define WAKE_STEP_SAMPLES (SAMPLE_RATE * WAKE_FEATURE_STEP_MS / 1000)

// Arena do preprocessador. Se o AllocateTensors falhar, o WakeWord tenta o dobro
// automaticamente e loga o tamanho efetivo — ajuste aqui depois de ver o log.
#define WAKE_PREPROC_ARENA_BYTES 16384

// Após um disparo, ignora este tanto de janelas de inferência antes de poder
// disparar de novo. Evita que o mesmo "Hey Luna" acione duas vezes. Com stride 2
// há ~50 inferências/s, então 50 ~= 1s de cool-off.
#define WAKE_REARM_WINDOWS 50

// Cooldown ao voltar para IDLE (rearm): suprime detecção por estas janelas
// enquanto o modelo recém-resetado vê áudio fresco e o eco da resposta morre.
// Sem isto, uma corrida entre captureTask e wakeTask deixa o modelo ainda-quente
// disparar sozinho logo após uma resposta. ~15 janelas * 30ms (stride 3) = ~450ms.
#define WAKE_SETTLE_WINDOWS 15

// Pré-buffer despejado ao servidor no instante do wake. A detecção só conclui
// depois da palavra terminar, então sem isto o início do comando ("Hey Luna,
// ACENDE a luz") chega cortado no provider. Vive na PSRAM.
#define WAKE_PREROLL_MS 240
#define WAKE_PREROLL_CHUNKS (WAKE_PREROLL_MS / 20) // chunks de 20ms

// Coleta de clipes de wake (material de treino, ver wake-training/README.md,
// "Coleta de disparos reais"). A cada wake, os últimos WAKE_CLIP_MS que o
// detector ouviu são guardados na PSRAM e enviados ao servidor como `wake_clip`
// DEPOIS que o turno acaba (volta a IDLE_LISTENING) — nunca disputam banda com
// o áudio do turno, então não entram no TTFAB. O servidor só grava com
// WAKE_CLIP_DIR configurado; sem isso descarta. 2 s cobrem a janela de 1,5 s
// do modelo com folga. Custa 2 * WAKE_CLIP_CHUNKS * ~642 B de PSRAM (~128 KB).
#define WAKE_CLIP_UPLOAD 1
#define WAKE_CLIP_MS 2000
#define WAKE_CLIP_CHUNKS (WAKE_CLIP_MS / 20) // chunks de 20ms
// Frames enviados por iteração do loop(): cada sendBIN pode bloquear com Wi-Fi
// ruim, e o loop() é quem cuida de ws.loop() e da FSM. 100 frames saem em ~25
// iterações, poucas dezenas de ms no caso normal.
#define WAKE_CLIP_FRAMES_PER_LOOP 4
// Espera em IDLE_LISTENING antes de começar a subir: um speaking_start que
// chegue depois de a janela pós-wake fechar ainda rotula o clipe como "com
// resposta" (e a última parte leva o valor definitivo ao servidor).
#define WAKE_CLIP_SEND_DELAY_MS 3000

// Bipe curto de confirmação, empurrado pelo buffer de playback (não pelo I2S
// direto) para não disputar o barramento com o playbackTask.
#define WAKE_CHIRP_FREQ_HZ 1200
#define WAKE_CHIRP_MS 80

// Periodicidade do log de custo (CPU/RAM) do detector.
#define WAKE_STATS_INTERVAL_MS 5000

// Janela de escuta após o wake word. Sem isto, se o servidor não enfileira uma
// resposta (você falou algo que ele ignorou, ou ficou em silêncio), a FSM fica
// presa em ACTIVE_STREAMING transmitindo pra sempre. A janela fecha e volta a
// exigir o wake word quando:
//   - houver WAKE_LISTEN_SILENCE_MS de silêncio (pico < WAKE_LISTEN_VOICE_PEAK), ou
//   - passar de WAKE_LISTEN_MAX_MS desde o wake (teto absoluto, cobre ruído alto).
// O caso normal nem chega aqui: o servidor manda speaking_start e a FSM vai para
// RESPONDING antes. Só vale como rede de segurança. WAKE_LISTEN_VOICE_PEAK deve
// ficar ACIMA do ruído de fundo do mic (ver audio_peak no log em silêncio).
//
// 2026-07-25: 2500ms disparava ANTES do servidor numa pergunta longa — uma
// pausa natural para pensar no meio da frase (pico < WAKE_LISTEN_VOICE_PEAK
// por só um instante) já fechava a janela localmente, cortando a captura sem
// o servidor nunca ter recebido a frase completa. Subido para 5000ms; o teto
// absoluto subiu junto para acomodar perguntas genuinamente longas.
//
// 2026-07-25 (cont.): mesmo com 5000ms, log real mostrou "pico max=15468,
// limiar=10000" — ou seja, o pico CRUZOU o limiar (provavelmente na própria
// "Hey Luna", dita com mais ênfase) e depois nunca mais, porque a frase
// seguinte é falada num tom mais casual/baixo. 10000 (~30% da escala) exigia
// volume de wake word, não de fala contínua normal. Baixado para 3000.
#define WAKE_LISTEN_VOICE_PEAK 3000  // pico (0..32767) que conta como fala
#define WAKE_LISTEN_SILENCE_MS 5000  // silêncio que fecha a janela
#define WAKE_LISTEN_MAX_MS 20000     // teto absoluto da janela pós-wake

// Janela de continuação: quando uma resposta termina de tocar (playback drenado
// + AEC_RESUME_DELAY_MS), a FSM volta direto para ACTIVE_STREAMING em vez de
// IDLE_LISTENING, para o usuário responder sem repetir o wake word. Enquanto
// ninguém fala, a janela fecha após FOLLOWUP_WINDOW_MS; depois da primeira fala
// (pico >= WAKE_LISTEN_VOICE_PEAK) valem as regras normais de silêncio e teto
// acima. Não abre quando RESPONDING sai pelo RESPONDING_TIMEOUT_MS — isso é
// falha, não fim de resposta. Nada muda no protocolo: o servidor só vê mais
// áudio chegando na sessão já aberta da sala.
#define FOLLOWUP_ENABLED 1
#define FOLLOWUP_WINDOW_MS 6000

// Diagnóstico do domínio de features: loga pico de áudio, min/max/média das
// features e a probabilidade crua máxima. Ligado: o hey_luna_ptbr_v2 acabou de
// entrar e o cutoff 0.85 ainda precisa ser calibrado no INMP441. Desligar
// depois de validar (economiza CPU/serial).
#define WAKE_DEBUG 1

// Despeja as features via Serial (base64) a cada WAKE_STATS_INTERVAL_MS, para
// rodar o modelo isolado no desktop. Só para depurar o "raw_max sempre 0" com
// áudio real; desligar depois. ~3s de contexto.
#define WAKE_DUMP_FEATURES 0
#define WAKE_DUMP_SLICES 300

// --- Timings de rede / FSM ---
// Rede de segurança análoga ao WAKE_LISTEN_MAX_MS: se o servidor mandar
// speaking_start e nunca mandar speaking_end (turno que não fecha no provider,
// conexão que morre sem close frame, resposta perdida), a FSM ficaria presa em
// RESPONDING para sempre — mic mudo (TX suspenso) e wake word desligada
// (shouldDetectWake() exige IDLE_LISTENING). Sem este teto só uma reautenticação
// (onAuthOk chama StateMachine::reset()) recupera o satélite.
//
// Contado desde o ÚLTIMO audio_response recebido, não desde o speaking_start:
// StateMachine::noteResponseAudio() rearma respondingSince a cada chunk (ver
// main.cpp:onAudioResponse). Antes disso o teto contava só a partir do início
// da resposta e ignorava áudio ainda chegando — uma resposta falada mais
// longa que 20s (o servidor agora despacha o áudio no ritmo real do
// playback, ver o relógio de mídia em Orchestrator.ts, então isso é comum)
// era cortada no meio mesmo com o provider ainda enviando. Agora o teto
// significa "20s SEM áudio novo", preservando a rede de segurança original
// (turno de fato travado no provider continua recuperando) sem impor limite
// à duração da resposta.
#define RESPONDING_TIMEOUT_MS 20000

#define AEC_RESUME_DELAY_MS 150    // silêncio após speaking_end antes de recapturar
#define PING_INTERVAL_MS 10000     // keep-alive
#define OFFLINE_WARN_MS 30000      // tempo offline antes do tom de aviso
#define WIFI_BACKOFF_START_MS 1000    // backoff exponencial: 1s, 2s, 4s...
#define WIFI_BACKOFF_MAX_MS 60000     // ...até 60s
#define WIFI_ATTEMPT_TIMEOUT_MS 8000  // janela mínima para uma associação concluir

// --- OTA (atualização de firmware pela rede, ver src/ota/OtaUpdater.h e ADR 012) ---
// Prazo para a imagem nova autenticar no servidor depois do primeiro boot. Sem
// auth_ok até lá, ela é marcada inválida e o satélite reinicia na anterior.
// Folga para Wi-Fi lento e servidor reiniciando; o servidor espera 7 min
// (OtaManager, rebootMs) antes de dar a OTA como perdida — mantenha abaixo disso.
#define OTA_VALIDATE_TIMEOUT_MS 300000
// Download parado (sem byte novo) antes de desistir e seguir na versão atual.
#define OTA_READ_TIMEOUT_MS 15000
// Entre o ota_result e o reinício: dá tempo da mensagem sair pela socket.
#define OTA_REBOOT_DELAY_MS 1000
// Gravou com o WebSocket caído: espera reconectar para mandar o ota_result até
// este teto, e reinicia de qualquer jeito (o device_info da versão nova confirma).
#define OTA_RESULT_MAX_WAIT_MS 10000
// ota_progress: a cada 5 pontos percentuais, ou a cada tanto mesmo parado
// (é o que mostra ao servidor que o download ainda está vivo).
#define OTA_PROGRESS_STEP_PCT 5
#define OTA_PROGRESS_HEARTBEAT_MS 5000
