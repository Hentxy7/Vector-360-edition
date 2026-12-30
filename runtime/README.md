# Vector360 teste1 — runtime mínimo

Primeiro marco do port do Vector antigo 1.2.1 (Nekki) pro Xbox 360 do Hent.
**Não é o jogo**: abre, loga, carrega a imagem guest e para antes de executar
código ARM (ainda não há tradução linkada).

## O que faz no console

1. Abre log em `game:/vector360.log` (ao lado do `default.xex`, flush a cada
   linha) espelhado no log do xsdk (`game:/default.log`). `game:/` é a pasta
   de onde o título foi lançado.
2. Lê `Vector.s3e` da mesma pasta (fallback: `Vector.img`, XE3U já
   descomprimido; também aceita `Vector.s3e` cru sem LZMA).
3. Descomprime o LZMA no console (decoder próprio, `lzma_alone.c`, validado
   no PC contra o arquivo real: sha256 do descomprimido bate com o python).
4. Parseia header/seções XE3U (`s3e_loader360.c`, formato conforme o
   VectorVita MIT; implementação própria, LE-safe em big-endian).
5. Aloca a memória guest, copia a imagem, zera a bss, aplica as 21.663
   relocações e liga os 352 binds nos stubs dos 344 imports (stub loga o
   nome quando chamado; nesta build só autoteste dos 3 primeiros).
6. Loga tamanhos, imports (todos, por família), relocs, binds, entry,
   FNV-1a da imagem pronta e `proximo passo: linkar codigo traduzido`.
7. Tela de status 720p (sem esticar) com os números e **medição de tempo
   por frame** (média/mín/máx ms, frames acima de 16,7 ms, stats do
   present) — infraestrutura pra medir os 60 fps depois, no console.
   Nada aqui declara 60 fps nem visual final.
8. Controles já mapeados conforme `../ESPEC.md` e logados ao apertar:
   cima (D-pad/analógico) = pulo, baixo = deslize, esquerda/direita =
   truques, A = confirmar, B = voltar, Start = pausa. Menus serão só
   D-pad + A/B, sem cursor. Nesta build de teste, **Back sai** pra dashboard.
   Gesto dispara no apertar, sem repetir ao segurar.

Se algo falhar (arquivo faltando, parse, GPU), o log diz o último passo e a
tela de status abre mesmo assim (fundo vermelho) quando a GPU deixa.

## Como testar (Hent)

Pasta no USB com dois arquivos lado a lado: `default.xex` + `Vector.s3e`
(o original do APK 1.2.1). Sem plugin, sem tocar no UsbdSecPatch.
Abrir pela dashboard, apertar uns controles, Back pra sair, mandar foto da
tela + `vector360.log`. Recuperação se travar: desligar e ligar.

## Build

```
make            # -> runtime/default.xex
make host-test  # valida LZMA+loader no PC contra ../probe/Vector.s3e
```

Usa o xsdk + toolchain completos do Xpotify
(`~/workspace/goals/player-de-m-sica-original-para-xbox-360/hidden_files/toolchains/`,
variáveis `XSDK`/`TOOLCHAIN` no Makefile). A toolchain em
`katana-zero-x360/probe-work/xsdk-gcc` é só C (sem libstdc++) e não linka
título xsdk — foi o único bloqueio encontrado, contornado assim.

## Limites

- Código ARM **não executa**; stubs ainda não são chamados pelo jogo.
- Sem assets/.dz, som, save, GLES — frentes seguintes.
- Frame timing é da tela de status, não de gameplay; 60 fps só se declara
  medido no console (ESPEC).
- Não testado em console nem emulador por quem buildou; o log é a prova.
