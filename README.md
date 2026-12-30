# Vector 360 Edition 1.0 Beta

Port nao oficial do **Vector antigo (1.2.1, Marmalade)** para o
**Xbox 360 desbloqueado (RGH/JTAG)**, feito por **Hent**
([github.com/Hentxy7](https://github.com/Hentxy7)).

> **Aviso:** projeto de fa, sem afiliacao com a Nekki. Este
> repositorio contem apenas o nosso codigo (runtime, ferramentas
> e preparador). **Nenhum asset, APK ou arquivo do jogo e
> distribuido aqui** — voce precisa da sua propria copia do
> Vector 1.2.1 (versionCode 5000103).

## Como instalar

1. Baixe a release (`default.xex`) e tenha o APK do Vector
   antigo **1.2.1** da sua copia.
2. Rode o preparador:
   `python3 tools/prepare.py seu-vector-1.2.1.apk`
   Ele extrai os assets do seu APK para a pasta `Vector360/`.
3. Copie a pasta `Vector360/` inteira para o USB ou HD do
   console e abra `Vector360/default.xex` pela dashboard
   (Aurora, Series360 etc.). Sem plugin, sem mexer no DashLaunch.
4. Capas para a dashboard ficam em `Vector360/Covers/`.
   Seu progresso fica em `Vector360/save/` — guarde essa pasta
   ao atualizar de versao.

## Controles

- **Analogico esquerdo**: cursor nos menus
- **A**: clicar/confirmar (segurar e mover arrasta)
- **B**: voltar
- **D-pad**: na fase — cima pula, baixo desliza,
  esquerda/direita truques
- **Analogico direito**: rola menus e a visao da fase
- **X**: gadget (Campo Eletrico)
- **Y**: reinicia a fase
- **Start**: pausa (cursor navega na pausa)
- **RT**: contador de FPS liga/desliga
- **Back**: sai para a dashboard

Extras: portugues por padrao, moedas infinitas, truques e
gadget desbloqueados, cutscenes em HD com legenda em portugues
(na versao completa), menu limpo sem botoes online.

## Duvidas e bugs

Discord: **hent_07** — manda o `vector360.log` junto ao relatar bug.

## Como funciona

O codigo ARM do `Vector.s3e` e traduzido estaticamente para
PowerPC (Project Nativ) e roda sobre uma reimplementacao da API
s3e/Marmalade e do OpenGL ES 2 para a GPU Xenos do 360,
inspirada no loader aberto
[VectorVita](https://github.com/PKpro4/VectorVita) (MIT).

## Licenca

Nosso codigo: **MIT** (ver `LICENSE`), com atribuicao ao
VectorVita (MIT, Copyright (c) 2026 PKpro4) pela referencia da
API s3e. O jogo Vector e seus assets pertencem a Nekki e nao
fazem parte deste repositorio.

---

# Vector 360 Edition 1.0 Beta (English)

Unofficial port of the **old Vector (1.2.1, Marmalade)** to the
**modded Xbox 360 (RGH/JTAG)**, by **Hent**
([github.com/Hentxy7](https://github.com/Hentxy7)).

> **Disclaimer:** fan project, not affiliated with Nekki. This
> repository contains only our code (runtime, tools, preparer).
> **No game assets, APK or game files are distributed here** —
> bring your own copy of Vector 1.2.1 (versionCode 5000103).

## Install

1. Download the release (`default.xex`) and get your own
   **Vector 1.2.1** APK.
2. Run `python3 tools/prepare.py your-vector-1.2.1.apk` — it
   extracts the assets from your APK into `Vector360/`.
3. Copy the whole `Vector360/` folder to the console USB/HDD
   and launch `Vector360/default.xex` from your dashboard.
   No plugin, no DashLaunch changes.
4. Dashboard covers live in `Vector360/Covers/`; your progress
   in `Vector360/save/` (keep it when updating).

## Controls

- **Left stick**: menu cursor · **A**: click/confirm ·
  **B**: back
- **D-pad** in level: up jump, down slide, left/right tricks
- **Right stick**: scroll menus / level view
- **X**: gadget · **Y**: restart level · **Start**: pause
- **RT**: FPS counter toggle · **Back**: exit to dashboard

Extras: Portuguese by default, infinite coins, tricks and
gadget unlocked, HD cutscenes with Portuguese subtitles (full
version), clean menu with no online buttons.

## Questions and bugs

Discord: **hent_07** — attach `vector360.log` when reporting a bug.

## How it works

The ARM code in `Vector.s3e` is statically translated to
PowerPC (Project Nativ) and runs on a reimplementation of the
s3e/Marmalade API and OpenGL ES 2 for the 360's Xenos GPU,
inspired by the open
[VectorVita](https://github.com/PKpro4/VectorVita) loader (MIT).

## License

Our code: **MIT** (see `LICENSE`), with attribution to
VectorVita (MIT, Copyright (c) 2026 PKpro4) for the s3e API
reference. Vector and its assets belong to Nekki and are not
part of this repository.
