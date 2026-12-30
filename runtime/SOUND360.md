# sound360 — integração (teste7, som)

Módulo novo: `sound360.h` / `sound360.c`. Nada em `s3e360.c`, `gl360.c`,
`recomp_support.c` ou `main.c` foi tocado por esta frente; os pontos
abaixo são para quem integrar. Sem plugin, sem tocar em DashLaunch/
UsbdSecPatch: é só código dentro do título, como o áudio do Xpotify.

## O que é

- Mixer software: 16 canais PCM mono 16-bit (rate/pitch/volume/pan
  interno/loop com `loopFrom`), resample linear p/ 48 kHz, soma com
  saturação int16. Semântica do `s3e_sound.c` do VectorVita (MIT).
- Música MP3 (44,1 kHz mono 128 kbps nos assets): arquivo inteiro em RAM
  (~1,8 MB), decode em streaming com minimp3 (CC0, `MINIMP3_ONLY_MP3`),
  resample linear 44,1→48 kHz, repeat 0 = p/ sempre.
- Saída xsdk igual à do Xpotify (`AudioEngine::feeder`): thread pthread,
  `xsdk_audio_open(8)` (~43 ms à frente), loop
  `xsdk_audio_next_frame(100)` → zera o frame 6×256 float planar →
  mixa 256 frames → FL/FR = int16/32768 → `xsdk_audio_queue_frame()`.
- Host (sem xsdk): backend nulo, `sound360_pump_null(frames)` avança o
  mixer e conta amostras nas estatísticas. Sem travar, determinístico.

## Flags — padrão desligado de propósito

`SOUND360_ENABLE=0` é o padrão: compila, mixer funciona via pump, mas
nenhuma thread/saída xsdk abre. Para ligar no console, compilar
`sound360.c` **e** quem despacha com as mesmas flags:

```
-DSOUND360_ENABLE=1 -DSOUND360_XSDK=1
```

e adicionar `sound360.c` ao `add_executable` do CMake. Com ENABLE=0,
**não** despachar os imports p/ o módulo: manter os stubs atuais do
`s3e360.c` (senão canal/música nunca avançam e
`GetFreeChannel`/`IsPlaying` congelam). Ou seja, no dispatch:

```c
#if SOUND360_ENABLE
    ... chama sound360_* ...
#else
    ... stub atual, intocado ...
#endif
```

## minimp3.h — falta copiar (1 passo)

`sound360.c` inclui `"minimp3.h"` se ele estiver no include path
(`__has_include`); sem ele, efeitos tocam e música retorna erro (loga).
A cópia pronta e provada no console é a do Xpotify, CC0 sem
modificações, commit `0dd168c43a4168a5954a8931d0c60f41ddf25322`,
SHA-256 `4cad6217a2aacbe0a0b3daef92832dc8b3c9157fead653b22d8e725708fb49a1`:

```
cp ~/workspace/goals/player-de-m-sica-original-para-xbox-360/files/Xpotify/third_party/minimp3/minimp3.h \
   ~/workspace/vector-x360/runtime/minimp3.h
```

(Só o `minimp3.h`; o `_ex.h` não é usado — decode é frame a frame sobre
o arquivo em RAM.) Esta frente não fez a cópia: um aviso de segurança da
sessão barrou copiar arquivos daquela árvore; o passo acima é do
integrador. Conferir o SHA depois de copiar.

## Pontos exatos no dispatch (`s3e360.c`, seção "som / musica")

Args guest já estão em `a[0..9]` (`a[4]` = 5º arg, da pilha guest).
Retorno em `ret` como hoje (0 ok / 1 erro, padrão s3e).

| import | chamada | leitura guest |
|---|---|---|
| `s3eSoundGetInt` | `ret = sound360_sound_get_int((int32_t)a[0])` | — |
| `s3eSoundSetInt` | `ret = sound360_sound_set_int((int32_t)a[0], (int32_t)a[1])` | — (log: prop 2, 22050) |
| `s3eSoundChannelSetInt` | `ret = sound360_channel_set_int((int32_t)a[0], (int32_t)a[1], (int32_t)a[2])` | — (log: ch 0, prop 3 volume, 256) |
| `s3eSoundChannelPlay` | validar `guest_ok(a[1], a[2]*2)` e `ret = sound360_channel_play_le((int32_t)a[0], guest_ptr(a[1]), a[2], (int32_t)a[3], a[4])` | PCM mono int16 **little-endian** em `a[1]`, `a[2]` amostras (log: 7971), `a[3]` repeat, `a[4]` loopFrom. Módulo copia+converte; guest pode liberar depois. Se `!guest_ok`, `ret = S3E_ERR` sem chamar. Cuidado overflow: checar `a[2] <= 0x40000000` antes de `a[2]*2`. |
| `s3eSoundGetFreeChannel` | `ret = (uint32_t)sound360_get_free_channel()` | — |
| `s3eSoundGetError` | `ret = (uint32_t)sound360_get_error()` | — |
| `s3eSoundStopAllChannels` | `ret = sound360_stop_all_channels()` | — |
| `s3eSoundPauseAllChannels` | `ret = sound360_pause_all_channels()` | — |
| `s3eSoundResumeAllChannels` | `ret = sound360_resume_all_channels()` | — (log: chamado na largada, sem pause antes; módulo aceita) |
| `s3eAudioPlay` | `guest_read_str(a[0], s0, ...)` como hoje; resolver com `resolve_read(s0, host_path, ...)`; se ok, `ret = sound360_audio_play_file(host_path, a[1])`, senão `S3E_ERR` | nome do arquivo em `a[0]` (ex.: `menu.mp3`), `a[1]` repeat (log: 0 = p/ sempre). **Não** usar o `file_open`+size do stub: o módulo lê o arquivo pelo caminho host resolvido. |
| `s3eAudioPlayFromBuffer` | se `!a[0] \|\| !a[1]`: `ret = S3E_ERR` (fallback p/ `s3eAudioPlay`, como no Vita e no log); senão validar `guest_ok(a[0], a[1])` e `ret = sound360_audio_play_buffer(guest_ptr(a[0]), a[1], a[2])` | bytes MP3 guest em `a[0]`, `a[1]` bytes, `a[2]` repeat. Módulo copia. |
| `s3eAudioStop` | `sound360_audio_stop(); ret = 0;` | — |
| `s3eAudioPause` | `ret = sound360_audio_pause()` | — |
| `s3eAudioResume` | `ret = sound360_audio_resume()` | — (sem pause antes retorna erro, como no Vita; o jogo chamou assim no log e seguiu) |
| `s3eAudioIsPlaying` | `ret = (uint32_t)sound360_audio_is_playing()` | — |
| `s3eAudioSetInt` | `ret = sound360_audio_set_int((int32_t)a[0], (int32_t)a[1])` | — (log: prop 0 volume, 256) |

Ao ligar, o estado stub (`g_channels`, `g_music`, `sound_update()` e
afins) fica morto atrás do `#if` — não remover nesta rodada, é o
fallback com ENABLE=0. `sound_update()` também é chamado fora da seção
de som (yield/swap): com ENABLE=1 essas chamadas viram no-op inofensivo
sobre o estado stub; não precisam sair.

## Pontos no `main.c`

1. Antes de chamar o entry (depois do `s3e360_init` está bom):
   `sound360_init(vlog);` — sobe o feeder. Se retornar 1, logar e seguir
   sem som (não abortar o teste).
2. Terminate do Guide: o xsdk guarda **uma** rotina
   (`xsdk_on_terminate`, a última substitui). Registrar uma rotina que
   chame `sound360_terminate_hook()` (só `xsdk_audio_close()`, sem lock
   — título congelado, igual ao Xpotify). Sem isso, sair pelo Guide com
   o cliente de áudio registrado é o suspeito clássico de travar tudo.
3. Saída limpa (Back/fim do entry): `sound360_shutdown()` antes de
   fechar tela/log. Ele acorda o feeder, faz join e libera tudo.

## O que falta provar no console (nada disto foi provado ainda)

- Build PPC com as flags + `minimp3.h` copiado (aqui só compilou no host
  e o ramo xsdk só passou por checagem de sintaxe com stub da API).
- Feeder convivendo com a thread do entry + GPU: ritmo de frames com som
  ligado vs. teste6 (~32/s na fase), `feeder_timeouts` e stats do xsdk
  (`xsdk_audio_stats`: silent/fewest_queued) no log.
- Som de verdade na TV: volume dos efeitos vs. música, clique no loop da
  música, efeito repetindo/loopFrom, pausa do Start (ResumeAll/AudioResume).
- Sair pelo Guide e pelo Back com música tocando, sem travar.
- Custo: decode MP3 + mix de até 16 canais na thread feeder. Estimativa:
  1 frame MP3 (1152 amostras) a cada ~26 ms de música + mix de 256
  frames a cada 5,3 ms — pequeno perto do jogo traduzido, mas é
  estimativa, não medição no Xenon. O lock do mixer é segurado durante
  decode+mix do bloco de 256; chamadas de som do jogo esperam no máximo
  esse bloco (sub-ms esperado; medir se houver travadinha nova).
- Latência: 8 frames à frente ≈ 43 ms + 1 frame ≈ 48 ms do
  `ChannelPlay` até a TV. Igual ao Xpotify; se o efeito parecer atrasado
  no pulo, baixar p/ 4 frames (21 ms) e medir `silent` no stats.

## Riscos conhecidos

- Thread feeder nasce na hardware thread de quem chama `sound360_init`
  (como o feeder do Xpotify; o `next_frame` sobe a prioridade p/ +1).
  Se disputar com a thread do entry, mover com `xsdk_thread_place`
  (hw 4/5 são o core livre no uso do Xpotify) — decisão de quem medir.
- `s3eAudioPlay` lê o arquivo inteiro na thread do jogo (1,8 MB do USB):
  pode dar uma engasgada na troca de música. Se aparecer, pré-ler ou
  mover a leitura p/ thread — não otimizar antes de medir.
- Cópia do PCM a cada `ChannelPlay` (efeito do log: 16 KiB): barata, mas
  se o jogo disparar efeitos grandes toda hora, vira custo no frame.
  Teto de 8M amostras/efeito e 32 MiB/música protegem de arg maluco.
- Pan não tem import: centro p/ tudo, como no Vita. Se algum efeito
  deveria sair de um lado só, isso não existe no s3e conhecido.
