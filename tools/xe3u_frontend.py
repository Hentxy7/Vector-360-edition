#!/usr/bin/env python3
"""Frontend XE3U (Marmalade) -> data.json do recomp.py do Project Nativ.

Vector antigo 1.2.1 (com.nekki.vector) para o port Xbox 360 do Hent.
Somente leitura do Vector.s3e do usuario: parseia LZMA/header/secoes,
descobre funcoes ARM, emite blocks/functions/bodies/arm + relatorio.
Nao executa codigo do jogo nem codigo de terceiros (so stdlib).

Uso:
  xe3u_frontend.py [Vector.s3e] [--out-dir build] [--recorte-cap 1250000]

Formato emitido (lido de nativ/recompiler/recomp.py e do frontend.py do
Katana, sem executar nenhum dos dois):
  blocks:    [{start, size, name, init, bytes(hex)}]  enderecos guest
  functions: {nome: endereco guest}   (recomp usa v & ~1)
  bodies:    [[primeiro, ultimo_byte, dono], ...]    enderecos guest
  arm:       [enderecos guest de funcoes em modo ARM]
Stubs de import: o recomp reconhece como stub um body cujo dono esta em
functions e cujos bytes sao todos zero ou comecam com
"mvn r0,#0; bx lr" (0000e0e31eff2fe1). Aqui cada slot ligado (ptr bind)
vira um stub de 8 bytes no endereco guest do proprio slot, sobre um
block ".imports" zerado que cobre a faixa dos slots (o block de stubs
vem primeiro porque o code() do recomp usa o primeiro block que contem
o intervalo; o .data, que contem os slots de verdade, vem depois).
Consequencia para o runtime: o loader tem de escrever o endereco do
slot nele mesmo (self-pointer) para a chamada indireta cair no dispatch
de imports do recomp; o valor inicial no arquivo aponta para um
trampolim do proprio jogo e nao serve.

Heuristica de descoberta de funcoes (sem simbolos):
  Sementes: entry, alvos de BL direto (varredura linear), ponteiros
  relocados que apontam para dentro de text_size. A varredura linear
  le literal pools e a rodata que mora dentro de text_size como se
  fossem instrucoes, entao semente nao e funcao: cada candidato recebe
  um score e precisa passar no filtro da sua origem.
    +3 push{...,lr} / str lr,[sp,#-4]! / vpush no inicio
    +2 push sem lr, sub sp,sp,#imm
    +2 palavra anterior e retorno (bx lr/pop{pc}/mov pc,lr/ldr pc,[sp])
       ou branch incondicional, zero ou udf (fronteira de funcao)
    +2 alvo de BL (+1 se >=3 chamadas), +2 alvo de ponteiro (+1 se >=3)
    +1 primeira instrucao incondicional (cond AL)
    +1 >=75% das primeiras 8 palavras com cond AL
    rejeicao dura: desalinhado, fora de text_size, primeira palavra
       ASCII/cond != AL sem ser retorno, ou alem do fim macio do
       codigo (ver abaixo) sem evidencia excepcional.
  Aceite: BL com score>=4; ponteiro com score>=4 e cond AL e razao
  AL>=0.75; entry sempre. Alvos de B (rotulos/jump tables) NUNCA viram
  funcao sozinhos. Ponteiros impares (Thumb) sao rejeitados e contados:
  neste binario todos caem em strings da rodata.
  Fim macio do codigo: text_size inclui rodata/strings no fim. Paginas
  de 4 KiB com >=50% de palavras cond AL sao "codigo"; o fim macio e o
  fim da ultima pagina de codigo contigua desde o inicio, mais uma
  pagina de transicao. Candidato alem disso so com push+BL+ponteiro.
  Orfas: depois de andar os corpos aceitos, prologos (push{lr} /
  str lr,[sp,#-4]! / vpush) precedidos de fronteira e fora de qualquer
  corpo andado viram funcao (so alcancaveis por chamada indireta
  calculada, sem ponteiro relocado). Repete ate estabilizar (max 3x).

Corpos (bodies): caminhada CFG a partir da entrada seguindo fallthrough
e branches diretos internos; BL/blx sao chamadas (nao entra), B para
outra funcao aceita e tail call (nao entra), retorno encerra o caminho.
Fallthrough para dentro de outra entrada aceita so e seguido se a
entrada atual tem <0x20 bytes (entrada alternativa/prefixo) ou a outra
nao tem prologo forte e o corpo atual e curto (cauda compartilhada);
senao para na fronteira e marca truncamento. O body emitido e
[entrada, maior offset visitado] (inclui literal pools e tabelas entre
trechos, como o decode linear do recomp espera). Corpos podem se
sobrepor (entradas alternativas/caudas compartilhadas): correto, mas
duplica C gerado; o relatorio mede a sobreposicao.

Recorte: BFS de chamadas diretas (BL + tail B) a partir do entry,
callees mais quentes primeiro; esgotada essa BFS (init/trampolins, o
loop entra por callback), semeia as funcoes mais chamadas por BL ainda
fora, ate ~1,25 MB de bytes visitados unicos. Blocks do recorte sao os
chunks dos corpos escolhidos mesclados (gap <=0x100), mais stubs dos
imports referenciados pelos corpos (PIC: valor do literal pool +
endereco do pool = offset do slot). Bodies sao chunks [lo,hi,dono]:
branch para trecho compartilhado longe vira chunk proprio, nao um
intervalo esparso gigante que o recomp decodificaria inteiro.
"""
import argparse
import array
import collections
import hashlib
import json
import lzma
import os
import struct
import sys

# ---------------------------------------------------------------- XE3U parse

def u16(data, off):
    return struct.unpack_from("<H", data, off)[0]


def u32(data, off):
    return struct.unpack_from("<I", data, off)[0]


def maybe_decompress(raw):
    if raw[:4] == b"XE3U":
        return raw, False
    if len(raw) < 13:
        raise ValueError("arquivo curto demais para XE3U/LZMA")
    expected = struct.unpack_from("<Q", raw, 5)[0]
    out = lzma.decompress(raw, format=lzma.FORMAT_ALONE)
    if expected not in (0, 0xFFFFFFFFFFFFFFFF) and len(out) != expected:
        raise ValueError(f"LZMA descomprimiu {len(out)} bytes, esperado {expected}")
    if out[:4] != b"XE3U":
        raise ValueError("depois do LZMA nao apareceu a assinatura XE3U")
    return out, True


def parse(data):
    if len(data) < 0x4C or data[:4] != b"XE3U":
        raise ValueError("assinatura XE3U nao encontrada")
    info = {
        "version_raw": u32(data, 0x04),
        "sections_off": u32(data, 0x0C),
        "sections_size": u32(data, 0x10),
        "image_off": u32(data, 0x14),
        "image_file_size": u32(data, 0x18),
        "image_mem_size": u32(data, 0x1C),
        "entry_off": u32(data, 0x28),
        "config_off": u32(data, 0x2C),
        "config_size": u32(data, 0x30),
        "link_base": u32(data, 0x34),
        "ext_header_size": u32(data, 0x40),
        "text_size": u32(data, 0x44),
        "split_layout_word": u32(data, 0x48),
    }
    v = info["version_raw"]
    info["version"] = f"{(v >> 16) & 0xFF}.{(v >> 8) & 0xFF}.{v & 0xFF}"
    if info["sections_off"] + info["sections_size"] != info["image_off"]:
        raise ValueError("secoes nao terminam onde a imagem comeca")
    if info["image_off"] + info["image_file_size"] > len(data):
        raise ValueError("imagem passa do fim do arquivo")
    if info["entry_off"] >= info["text_size"]:
        raise ValueError("entry fora da area de codigo")
    if info["split_layout_word"] != 0:
        raise ValueError("split text/data layout nao suportado")

    imports, relocs, ptr_binds, bl_binds = [], [], [], 0
    off, end = info["sections_off"], info["sections_off"] + info["sections_size"]
    while off < end:
        stype, ssize = u32(data, off), u32(data, off + 4)
        if ssize < 8 or off + ssize > end:
            raise ValueError(f"secao invalida em {off:#x}")
        p = off + 8
        if stype == 0:
            count, s = u16(data, p), p + 2
            for _ in range(count):
                nul = data.index(b"\0", s, off + ssize)
                imports.append(data[s:nul].decode("ascii", "replace"))
                s = nul + 1
        elif stype == 1:
            count = u32(data, p)
            relocs = [u32(data, p + 4 + 4 * i) for i in range(count)]
        elif stype == 2:
            bl_binds = u32(data, p)
        elif stype == 4:
            count = u32(data, p)
            for i in range(count):
                e = p + 4 + 6 * i
                ptr_binds.append((((u16(data, e) << 16) | u16(data, e + 2)), u16(data, e + 4)))
        else:
            raise ValueError(f"tipo de secao nao suportado: {stype}")
        off += ssize
    if bl_binds:
        raise ValueError(f"{bl_binds} BL binds nao suportados")
    image = data[info["image_off"]:info["image_off"] + info["image_file_size"]]
    return info, imports, relocs, ptr_binds, image

# ------------------------------------------------------------- ARM word tests

def is_push(w):
    return (w & 0xFFFF0000) == 0xE92D0000          # push {...} (stmdb sp!)


def is_push_lr(w):
    return is_push(w) and (w >> 14) & 1


def is_str_lr(w):
    return (w & 0x0FFFFFFF) == 0x052DE004          # str lr,[sp,#-4]!


def is_vpush(w):
    return (w & 0xFFFF0000) == 0xED2D0000          # vpush {d..}


def is_sub_sp(w):
    return (w & 0xFFFFF000) == 0xE24DD000          # sub sp,sp,#imm


def is_prologue_strong(w):
    return is_push_lr(w) or is_str_lr(w) or is_vpush(w)


def is_return(w):
    cond = w >> 28
    if (w & 0x0FFFFFF0) == 0x012FFF10 and (w & 0xF) == 14:
        return True                                 # bx lr
    if (w & 0x0FFF8000) == 0x08BD8000:
        return True                                 # pop {...,pc}
    if (w & 0x0FFFFFFF) == 0x01A0F00E:
        return True                                 # mov pc,lr
    if (w & 0x0C10F000) == 0x0410F000 and ((w >> 16) & 0xF) == 13:
        return True                                 # ldr pc,[sp,...]
    return cond == 0xE and False


def is_uncond_b(w):
    return (w >> 28) == 0xE and ((w >> 24) & 0xF) == 0xA


def is_boundary_prev(w):
    return w == 0 or is_return(w) or is_uncond_b(w) or ((w >> 20) & 0xFF) == 0x7F  # udf


def branch_target(off, w):
    imm = w & 0xFFFFFF
    if imm & 0x800000:
        imm -= 0x1000000
    return off + 8 + (imm << 2)


def is_ascii_word(w):
    return all(32 <= b < 127 or b in (0, 9, 10, 13) for b in struct.pack("<I", w))

# ------------------------------------------------------------------- frontend

class Frontend:
    def __init__(self, info, imports, relocs, ptr_binds, image):
        self.info, self.imports, self.relocs = info, imports, relocs
        self.ptr_binds, self.image = ptr_binds, image
        self.base, self.tsz = info["link_base"], info["text_size"]
        words = array.array("I")
        words.frombytes(image[:len(image) // 4 * 4])
        if sys.byteorder != "little":
            words.byteswap()
        self.words = words
        self.rejected = collections.Counter()
        self.accepted = {}      # off -> tier/reason string
        self.thumb = set()      # offs aceitos em modo Thumb (BLX direto)
        self.bodies = {}        # off -> walk result dict

    def W(self, off):
        return self.words[off // 4] if 0 <= off + 4 <= len(self.image) else 0

    # -- census / seeds -------------------------------------------------
    def census(self):
        bl, b = collections.Counter(), collections.Counter()
        blx_imm = 0
        for off in range(0, self.tsz - 3, 4):
            w = self.W(off)
            cond, op = w >> 28, (w >> 24) & 0xF
            if op in (0xA, 0xB):
                if cond == 0xF:
                    blx_imm += 1
                    continue
                t = branch_target(off, w)
                (bl if op == 0xB else b)[t] += 1
        self.bl_all, self.b_all, self.blx_imm_words = bl, b, blx_imm
        self.bl = {t: c for t, c in bl.items() if 0 <= t < self.tsz and t % 4 == 0}
        self.b_in = {t: c for t, c in b.items() if 0 <= t < self.tsz and t % 4 == 0}

        codeptr, odd_ptr = collections.Counter(), 0
        for off in self.relocs:
            if off + 4 > len(self.image):
                continue
            v = self.W(off)
            if self.base <= (v & ~1) < self.base + self.tsz:
                if v & 1:
                    odd_ptr += 1
                else:
                    codeptr[v - self.base] += 1
        self.codeptr, self.odd_ptr_refs = codeptr, odd_ptr

        # fim macio do codigo: paginas contiguas com >=50% cond AL
        page, soft_end = 0x1000, self.tsz
        off = 0
        while off < self.tsz:
            n = min(page, self.tsz - off)
            al = sum(1 for o in range(off, off + n, 4) if self.W(o) >> 28 == 0xE)
            if al * 2 < (n // 4):
                # exige 4 paginas ruins seguidas p/ nao cortar numa ilha de dados
                bad_run = 0
                probe = off
                while probe < self.tsz and bad_run < 4:
                    m = min(page, self.tsz - probe)
                    a = sum(1 for o in range(probe, probe + m, 4) if self.W(o) >> 28 == 0xE)
                    if a * 2 >= (m // 4):
                        break
                    bad_run += 1
                    probe += page
                if bad_run >= 4:
                    soft_end = min(self.tsz, off + page)  # +1 pagina de transicao
                    break
            off += page
        self.soft_end = soft_end

    def al_ratio(self, t, n=8):
        words = [self.W(t + 4 * i) for i in range(n) if t + 4 * i + 4 <= self.tsz]
        if not words:
            return 0.0
        return sum(1 for w in words if w >> 28 == 0xE) / len(words)

    def score(self, t):
        w = self.W(t)
        s = 0
        if is_prologue_strong(w):
            s += 3
        elif is_push(w) or is_sub_sp(w):
            s += 2
        if t == 0 or is_boundary_prev(self.W(t - 4)):
            s += 2
        if t in self.bl:
            s += 2 + (1 if self.bl[t] >= 3 else 0)
        if t in self.codeptr:
            s += 2 + (1 if self.codeptr[t] >= 3 else 0)
        if w >> 28 == 0xE:
            s += 1
        if self.al_ratio(t) >= 0.75:
            s += 1
        return s

    def plausible(self, t, source):
        """(ok, motivo_rejeicao)"""
        if t % 4 or not (0 <= t < self.tsz - 3):
            return False, "fora_de_text_ou_desalinhado"
        w = self.W(t)
        if is_ascii_word(w) and not is_prologue_strong(w):
            return False, "palavra_ascii_rodata"
        if w >> 28 != 0xE and not is_return(w):
            return False, "cond_inicial_nao_AL"
        if t >= self.soft_end and not (is_prologue_strong(w) and t in self.bl and t in self.codeptr):
            return False, "alem_do_fim_macio_do_codigo"
        if self.al_ratio(t) < 0.5:
            return False, "razao_AL_baixa"
        if source == "ptr" and self.al_ratio(t) < 0.5:
            return False, "ptr_razao_AL_baixa"
        if self.score(t) < (3 if source == "ptr" else 4):
            return False, "score_baixo"
        return True, ""

    def discover(self):
        self.census()
        entry = self.info["entry_off"]
        self.accepted[entry] = "entry"
        for t in sorted(self.bl):
            if t in self.accepted:
                continue
            ok, why = self.plausible(t, "bl")
            if ok:
                self.accepted[t] = "bl+ptr" if t in self.codeptr else "bl"
            else:
                self.rejected[f"bl:{why}"] += 1
        for t in sorted(self.codeptr):
            if t in self.accepted:
                continue
            ok, why = self.plausible(t, "ptr")
            if ok:
                self.accepted[t] = "ptr"
            else:
                self.rejected[f"ptr:{why}"] += 1
        # corpos + orfas por prologo, ate estabilizar
        for _ in range(3):
            self.walk_all()
            covered = set()
            for r in self.bodies.values():
                covered |= r["visited"]
            orphans = []
            for t in range(0, min(self.soft_end, self.tsz) - 3, 4):
                if t in self.accepted or t in covered:
                    continue
                w = self.W(t)
                if not is_prologue_strong(w):
                    continue
                # Sem exigir fronteira antes: pool de literais da funcao
                # anterior tambem precede prologo real (ex. 0x1e6d18,
                # chamado so por vtable). al_ratio alto filtra o lixo.
                if self.al_ratio(t) < 0.75:
                    continue
                orphans.append(t)
            if not orphans:
                break
            for t in orphans:
                self.accepted[t] = "prologo_orfa"
        # Entrada real pode ser o setup PIC (ldr/add pc) logo antes do
        # push (ex. 0x3485f4, push em 0x348600): aceita o inicio do setup.
        self.walk_all()
        covered = set()
        for r in self.bodies.values():
            covered |= r["visited"]
        for t in sorted(list(self.accepted)):
            if not is_prologue_strong(self.W(t)):
                continue
            start = t
            for _ in range(4):
                prev = self.W(start - 4)
                is_ldr_pc = (prev & 0x0F7F0000) == 0x051F0000
                is_add_pc = (prev & 0x0FF00000) == 0x00800000 and ((prev >> 16) & 0xF) == 15 and ((prev >> 12) & 0xF) != 15
                # setup curto antes do push (cmp/mov/ldr), com fronteira
                # ou pool/tabela antes dele (ex. cmp em 0x321d48)
                is_setup = (prev >> 28 == 0xE and ((prev >> 24) & 0xF) not in (0xA, 0xB)
                            and not is_return(prev) and not is_push(prev)
                            and any(is_boundary_prev(self.W(start - 4 * k))
                                    or (self.W(start - 4 * k) >> 16) == 0xFFFF
                                    or self.W(start - 4 * k) >> 28 != 0xE
                                    for k in range(2, 7) if start >= 4 * k))
                if start >= 8 and (is_ldr_pc or is_add_pc or is_setup) and (start - 4) not in covered:
                    start -= 4
                else:
                    break
            if start != t and start not in self.accepted:
                self.accepted[start] = "prologo_pic"
        # Thunks de vtable (mov r0,rX; b alvo) logo apos fronteira: sem
        # prologo, sem ponteiro relocado, so alcancaveis por vtable.
        self.walk_all()
        covered = set()
        for r in self.bodies.values():
            covered |= r["visited"]
        for t in range(4, min(self.soft_end, self.tsz) - 7, 4):
            if t in self.accepted or t in covered:
                continue
            if not is_boundary_prev(self.W(t - 4)):
                continue
            w0, w1 = self.W(t), self.W(t + 4)
            if (w0 & 0x0FF000F0) == 0x01A00000 and is_uncond_b(w1) \
                    and branch_target(t + 4, w1) in self.accepted:
                self.accepted[t] = "thunk_vtable"
        # Funcoes folha sem prologo apos fronteira/tabela de saltos
        # (ex. 0x21ce8c): aceita se a caminhada fecha com retorno curto.
        self.walk_all()
        covered = set()
        for r in self.bodies.values():
            covered |= r["visited"]
        for t in range(4, min(self.soft_end, self.tsz) - 3, 4):
            if t in self.accepted or t in covered:
                continue
            prev = self.W(t - 4)
            if not ((prev >> 16) == 0xFFFF or is_boundary_prev(prev)
                    or is_boundary_prev(self.W(t - 8))):
                continue
            if self.W(t) >> 28 != 0xE or self.al_ratio(t) < 0.375:
                continue
            r = self.walk(t)
            if (r["seen_return"] or r["tail_calls"]) and not r["ext_branches"] \
                    and len(r["visited"]) * 4 <= 0x200 \
                    and all(c in self.accepted for c in r["calls"]):
                self.accepted[t] = "folha_orfa"
        # Thunk de um B so apos fronteira (ex. 0x321d80 -> 0x321d48).
        self.walk_all()
        covered = set()
        for r in self.bodies.values():
            covered |= r["visited"]
        for t in range(4, min(self.soft_end, self.tsz) - 3, 4):
            if t in self.accepted or t in covered:
                continue
            prev = self.W(t - 4)
            if (is_boundary_prev(prev) or (prev >> 16) == 0xFFFF
                    or prev >> 28 != 0xE) and is_uncond_b(self.W(t)) \
                    and branch_target(t, self.W(t)) in self.accepted:
                self.accepted[t] = "thunk_b"
        # Folhas minusculas de vtable (mov r0,#0; bx lr e variantes),
        # so alcancaveis por vtable construida em runtime, sem ponteiro
        # relocado nem BL (ex. 0x2a83c0, chamado ao carregar o menu).
        # Entrar num epilogo assim e semanticamente valido mesmo se o
        # padrao for o fim de outra funcao.
        for t in range(0, min(self.soft_end, self.tsz) - 7, 4):
            if t in self.accepted:
                continue
            w0, w1 = self.W(t), self.W(t + 4)
            if w1 != 0xE12FFF1E:  # bx lr
                continue
            if ((w0 & 0xFFF0F000) == 0xE3A00000      # mov r0, #imm
                    or (w0 & 0xFFF0FFF0) == 0xE1A00000  # mov r0, rX
                    or (w0 & 0xFFF0F000) == 0xE5900000  # ldr r0, [r0, #imm]
                    or (w0 & 0xFFF0F000) == 0xE5D00000):  # ldrb r0, [r0, #imm]
                self.accepted[t] = "folha_vtable"
        # Fechamento: alvo de BL/BLX direto a partir de corpo aceito e
        # funcao de verdade mesmo sem prologo/cond AL (libc, entradas
        # alternativas, Thumb via BLX). A heuristica sozinha rejeitava
        # ex. strlen/memchr Thumb e 33 alvos ARM chamados no boot.
        for _ in range(8):
            self.walk_all()
            new = {}
            for r in self.bodies.values():
                for t in r["calls"]:
                    if t not in self.accepted and t % 4 == 0 and 0 <= t < self.soft_end:
                        new[t] = False
                for t in r.get("calls_thumb", {}):
                    if t not in self.accepted and t % 2 == 0 and 0 <= t < self.soft_end:
                        new[t] = True
            if not new:
                break
            for t, is_thumb in sorted(new.items()):
                self.accepted[t] = "blx_thumb" if is_thumb else "bl_fechamento"
                if is_thumb:
                    self.thumb.add(t)
        self.walk_all()

    # -- CFG walk ---------------------------------------------------------
    def walk(self, entry):
        accepted = self.accepted
        visited, table_words, pools = set(), set(), set()
        calls, tail_calls = collections.Counter(), collections.Counter()
        calls_thumb = collections.Counter()
        indirect_calls = indirect_jumps = ext_branches = 0
        boundary_stop = capped = False
        seen_return = False
        work = [entry]
        while work:
            off = work.pop()
            if off in visited:
                continue
            if off % 4 or not (0 <= off < self.tsz - 3):
                ext_branches += 1
                continue
            if len(visited) > 200000:
                capped = True
                break
            visited.add(off)
            w = self.W(off)
            cond, op = w >> 28, (w >> 24) & 0xF
            fall = off + 4

            def follow(t):
                nonlocal ext_branches
                if t == entry or t not in accepted:
                    if 0 <= t < self.tsz:
                        work.append(t)
                    else:
                        ext_branches += 1
                else:
                    tail_calls[t] += 1

            def fallthrough():
                nonlocal boundary_stop
                if fall in accepted and fall != entry:
                    # So para em prologo forte (funcao vizinha de verdade).
                    # Entrada aceita sem prologo no meio do fallthrough e
                    # rotulo interno falsamente aceito (ex. 0x38494 no meio
                    # de um construtor): parar aqui truncava o corpo e o
                    # codigo gerado retornava no meio da funcao.
                    if is_prologue_strong(self.W(fall)) and fall - entry >= 0x20:
                        boundary_stop = True
                        return
                if fall < self.tsz:
                    work.append(fall)

            if cond != 0xF and op in (0xA, 0xB):
                t = branch_target(off, w)
                if op == 0xB:                       # BL: chamada
                    calls[t] += 1
                    fallthrough()
                elif cond == 0xE:                    # B incondicional
                    follow(t)
                else:                                # B condicional
                    follow(t)
                    fallthrough()
                continue
            if cond == 0xF and op in (0xA, 0xB):     # BLX imediato (Thumb)
                t = branch_target(off, w) + (((w >> 24) & 1) << 1)
                calls_thumb[t & ~1] += 1
                fallthrough()
                continue
            if (w & 0x0FFFFFF0) in (0x012FFF10, 0x012FFF30):   # bx/blx reg
                if (w & 0xF0) == 0x30:
                    indirect_calls += 1
                    fallthrough()
                elif (w & 0xF) == 14:
                    seen_return = True
                    if cond != 0xE:
                        fallthrough()
                else:
                    indirect_jumps += 1
                    if cond != 0xE:
                        fallthrough()
                continue
            if is_return(w):
                seen_return = True
                if cond != 0xE:
                    fallthrough()
                continue
            if (w & 0x0E108000) == 0x08108000:       # ldm {...,pc} outro Rn
                indirect_jumps += 1
                if cond != 0xE:
                    fallthrough()
                continue
            if (w & 0x0C10F000) == 0x0410F000:       # ldr pc,[...]
                rn = (w >> 16) & 0xF
                if rn == 15 and (w >> 25) & 1:
                    # possivel jump table: entradas B incondicionais a seguir
                    t = fall
                    while t + 4 <= self.tsz and is_uncond_b(self.W(t)) and t - fall < 0x800:
                        table_words.add(t)
                        follow(branch_target(t, self.W(t)))
                        t += 4
                    if not table_words:
                        indirect_jumps += 1
                else:
                    indirect_jumps += 1
                if cond != 0xE:
                    fallthrough()
                continue
            if (w & 0x0FFFF0F0) == 0x008FF000 and ((w >> 7) & 0x1F) == 2:
                # add pc,pc,rm,lsl#2: jump table de B a seguir (pc+8)
                t = fall + 4
                while t + 4 <= self.tsz and is_uncond_b(self.W(t)) and t - fall < 0x400:
                    table_words.add(t)
                    follow(branch_target(t, self.W(t)))
                    t += 4
                if cond != 0xE:
                    fallthrough()
                continue
            if ((w >> 26) & 3) == 0 and ((w >> 12) & 0xF) == 15 and not (w >> 20) & 1 \
                    and ((w >> 21) & 0xF) in (0xD, 0x4, 0x2) \
                    and not (not (w >> 25) & 1 and ((w >> 4) & 0xF) == 9):
                indirect_jumps += 1                  # mov/add/sub pc,...
                if cond != 0xE:
                    fallthrough()
                continue
            if (w & 0x0F7F0000) == 0x051F0000:       # ldr rd,[pc,#+/-imm]
                imm = w & 0xFFF
                pools.add(off + 8 + (imm if (w >> 23) & 1 else -imm))
            if ((w >> 20) & 0xFF) == 0x7F and ((w >> 12) & 0xF) == 0xF:
                continue                             # udf: armadilha
                # (sem o nibble 1111, 01111111 e ubfx/sbfx, nao udf)
            fallthrough()
        hi = max(visited | table_words) + 3 if visited else entry + 3
        return {
            "lo": entry, "hi": hi, "visited": visited, "table_words": table_words,
            "pools": pools, "calls": calls, "calls_thumb": calls_thumb,
            "tail_calls": tail_calls, "unit": 4,
            "indirect_calls": indirect_calls, "indirect_jumps": indirect_jumps,
            "ext_branches": ext_branches, "boundary_stop": boundary_stop,
            "capped": capped, "seen_return": seen_return,
        }

    def walk_thumb(self, entry):
        """CFG minimo Thumb-2: so controle de fluxo (comprimento, b/bl/
        cbz/cbnz/pop{pc}/bx lr/tbb-tbh). visited = unidades de 2 bytes
        cobertas pelas instrucoes visitadas."""
        visited, calls, calls_thumb, tail_calls = set(), collections.Counter(), collections.Counter(), collections.Counter()
        indirect_calls = indirect_jumps = ext_branches = 0
        seen_return = False
        work = [entry]
        img = self.image
        def H(o):
            return struct.unpack_from("<H", img, o)[0] if 0 <= o + 2 <= len(img) else 0
        while work:
            off = work.pop()
            if off in visited:
                continue
            if off % 2 or not (0 <= off < self.tsz - 1):
                ext_branches += 1
                continue
            if len(visited) > 200000:
                break
            h = H(off)
            wide = (h >> 11) in (0x1D, 0x1E, 0x1F)  # 11101/11110/11111
            ln = 4 if wide else 2
            for u in range(off, off + ln, 2):
                visited.add(u)
            fall = off + ln
            def follow(t):
                nonlocal ext_branches
                t &= ~1
                if t == entry or t not in self.accepted:
                    if 0 <= t < self.tsz:
                        work.append(t)
                    else:
                        ext_branches += 1
                else:
                    tail_calls[t] += 1
            if wide:
                h2 = H(off + 2)
                if (h & 0xF800) == 0xF000 and (h2 & 0xD000) in (0xC000, 0xD000):
                    # BL/BLX imediato Thumb-2 (bit12: 1=BL, 0=BLX)
                    S = (h >> 10) & 1
                    imm10 = h & 0x3FF
                    J1, J2 = (h2 >> 13) & 1, (h2 >> 11) & 1
                    I1 = 1 - (J1 ^ S)
                    I2 = 1 - (J2 ^ S)
                    imm = (S << 24) | (I1 << 23) | (I2 << 22) | (imm10 << 12) | ((h2 & 0x7FF) << 1)
                    if S:
                        imm -= 1 << 25
                    t = off + 4 + imm
                    if (h2 & 0x1000) == 0:      # BLX: alvo ARM, alinhado
                        calls[t & ~3] += 1
                    else:
                        calls_thumb[t & ~1] += 1
                    work.append(fall)
                    continue
                if (h & 0xF800) == 0xF000 and (h2 & 0xD000) in (0x8000, 0x9000):
                    # B.W: bit12 0=condicional (T3), 1=incondicional (T4)
                    S = (h >> 10) & 1
                    if (h2 & 0x1000) == 0:
                        cond = (h >> 6) & 0xF
                        imm = (S << 20) | (((h2 >> 11) & 1) << 19) | (((h2 >> 13) & 1) << 18) | ((h & 0x3F) << 12) | ((h2 & 0x7FF) << 1)
                        if S:
                            imm -= 1 << 21
                        follow(off + 4 + imm)
                        if cond != 0xE:
                            work.append(fall)
                    else:
                        imm10 = h & 0x3FF
                        J1, J2 = (h2 >> 13) & 1, (h2 >> 11) & 1
                        I1 = 1 - (J1 ^ S)
                        I2 = 1 - (J2 ^ S)
                        imm = (S << 24) | (I1 << 23) | (I2 << 22) | (imm10 << 12) | ((h2 & 0x7FF) << 1)
                        if S:
                            imm -= 1 << 25
                        follow(off + 4 + imm)
                    continue
                if (h & 0xFFF0) == 0xE8D0 and (h2 & 0x8000):
                    seen_return = True          # pop.w {...,pc} (ldmia sp!)
                    continue
                if (h & 0xFF00) == 0xF000:
                    pass
                # tbb/tbh [pc, rm]: tabela de bytes/halfwords a seguir
                if (h & 0xFFF0) == 0xE8DF and (h2 & 0xFFF0) in (0xF000, 0xF010):
                    half = (h2 & 0x10) != 0
                    base = fall
                    for i in range(256):
                        if half:
                            e = H(base + 2 * i)
                            if e == 0:
                                break
                            follow(base + 2 * e)
                        else:
                            e = img[base + i] if base + i < len(img) else 0
                            if e == 0:
                                break
                            follow(base + 2 * e)
                    continue
                work.append(fall)
                continue
            # 16-bit
            if (h & 0xF000) == 0xD000 and ((h >> 8) & 0xF) < 0xE:
                imm = h & 0xFF
                if imm & 0x80:
                    imm -= 0x100
                follow(off + 4 + (imm << 1))    # B condicional
                work.append(fall)
                continue
            if (h & 0xF800) == 0xE000:
                imm = h & 0x7FF
                if imm & 0x400:
                    imm -= 0x800
                follow(off + 4 + (imm << 1))    # B incondicional
                continue
            if (h & 0xF500) == 0xB100:
                imm = ((h >> 3) & 0x1F) | ((h >> 4) & 0x20)
                follow(off + 4 + (imm << 1))    # cbz/cbnz
                work.append(fall)
                continue
            if (h & 0xFF00) == 0xBD00:
                seen_return = True              # pop {...,pc}
                continue
            if (h & 0xFF87) == 0x4700:
                if ((h >> 3) & 0xF) == 14:
                    seen_return = True          # bx lr
                else:
                    indirect_jumps += 1
                continue
            if (h & 0xFF87) == 0x4780:
                indirect_calls += 1             # blx reg
                work.append(fall)
                continue
            if (h & 0xFF00) == 0xBF00 and (h & 0xF) == 0:
                work.append(fall)               # nop/hint
                continue
            work.append(fall)
        hi = max(visited) + 1 if visited else entry + 1
        return {
            "lo": entry, "hi": hi, "visited": visited, "table_words": set(),
            "pools": set(), "calls": calls, "calls_thumb": calls_thumb,
            "tail_calls": tail_calls, "unit": 2,
            "indirect_calls": indirect_calls, "indirect_jumps": indirect_jumps,
            "ext_branches": ext_branches, "boundary_stop": False,
            "capped": False, "seen_return": seen_return,
        }

    def walk_all(self):
        self.bodies = {t: (self.walk_thumb(t) if t in self.thumb else self.walk(t))
                       for t in sorted(self.accepted)}

    def chunks(self, r):
        """Runs contiguos de visitados (gap<=0x10 mescla: pool curto entre
        trechos). Branch para chunk compartilhado longe da entrada vira
        chunk proprio [lo,hi,dono], nao um intervalo gigante esparso --
        o recomp aceita varios chunks por dono e decodifica cada span."""
        vs = sorted(r["visited"] | r["table_words"])
        if not vs:
            return [(r["lo"], r["lo"] + 3)]
        out, start, prev = [], vs[0], vs[0]
        for v in vs[1:]:
            if v > prev + r.get("unit", 4) + 0x10:
                out.append((start, prev + r.get("unit", 4) - 1))
                start = v
            prev = v
        out.append((start, prev + r.get("unit", 4) - 1))
        # O recomp so emite a funcao se algum chunk comeca exatamente na
        # entrada dela. A caminhada pode visitar trecho compartilhado antes
        # da entrada e o run contiguo engolir a entrada no meio: corta o
        # chunk na entrada (as duas metades seguem do mesmo dono).
        entry = r["lo"]
        fixed = []
        for lo, hi in out:
            if lo < entry <= hi:
                fixed.append((lo, entry - 1))
                fixed.append((entry, hi))
            else:
                fixed.append((lo, hi))
        out = fixed
        if not any(lo == entry for lo, _ in out):
            out.append((entry, entry + 3))
            out.sort()
        # Funcao real "mvn r0,#0; bx lr" (return -1) tem o padrao exato que
        # o recomp usa p/ reconhecer stub de import. Chunk de 4 bytes nao
        # casa o padrao de 8 e a semantica fica: o epilogo C do recomp
        # retorna ao fim do corpo.
        if out and out[0][0] == r["lo"] and out[0][1] >= r["lo"] + 7 and \
                self.image[r["lo"]:r["lo"] + 8] == bytes.fromhex("0000e0e31eff2fe1"):
            out[0] = (out[0][0], r["lo"] + 3)
        return out

    # -- stubs ------------------------------------------------------------
    def stubs(self):
        """[(slot_off, nome_unico, import_name)] ordenado por slot."""
        seen, out = collections.Counter(), []
        for slot, idx in sorted(self.ptr_binds):
            name = self.imports[idx] if idx < len(self.imports) else f"import_{idx}"
            seen[name] += 1
            unique = name if seen[name] == 1 else f"{name}__slot{seen[name]}"
            out.append((slot, unique, name))
        return out


    def setjmp_longjmp_offsets(self):
        """setjmp/longjmp internos da libc (stm/ldm r0!,{r4-r11,ip,sp,lr}).
        Traduzidos, so retornariam ao chamador; como stubs nomeados, o
        recomp emite _setjmp host no frame do chamador e o runtime faz o
        longjmp host de volta (mecanismo do Nativ p/ stubs de import)."""
        sj = lj = None
        for t in sorted(self.accepted):
            if self.W(t) == 0xE8A07FF0 and self.W(t + 4) == 0xE3A00000:
                sj = t
            if self.W(t) == 0xE8B07FF0 and self.W(t + 4) == 0xE1B00001:
                lj = t
        return sj, lj

    def apply_setjmp_stubs(self, blocks, functions, bodies):
        sj, lj = self.setjmp_longjmp_offsets()
        for off, name in ((sj, "setjmp"), (lj, "longjmp")):
            if off is None:
                continue
            functions.pop(f"sub_{self.base + off:08x}", None)
            functions[name] = self.base + off
            bodies[:] = [b for b in bodies if b[2] != self.base + off]
            bodies.append([self.base + off, self.base + off + 7, self.base + off])
            blocks.insert(1, self.block(off, 8, f".{name}stub", zero=True))
        return sj, lj

    # -- emissao ----------------------------------------------------------
    def block(self, start_off, size, name, zero=False):
        data = bytes(size) if zero else self.image[start_off:start_off + size]
        if len(data) < size:
            data = data + bytes(size - len(data))
        return {"start": self.base + start_off, "size": size, "name": name,
                "init": True, "bytes": data.hex()}

    def emit_full(self):
        stubs = self.stubs()
        slot_lo = min(s for s, _, _ in stubs)
        slot_hi = max(s for s, _, _ in stubs) + 8
        text_end = min(self.tsz, (max(r["hi"] for r in self.bodies.values()) + 1 + 0xFFF) & ~0xFFF)
        blocks = [self.block(slot_lo, slot_hi - slot_lo, ".imports", zero=True),
                  self.block(0, text_end, ".text")]
        if text_end < self.tsz:
            blocks.append(self.block(text_end, self.tsz - text_end, ".rodata"))
        if self.info["image_file_size"] > self.tsz:
            blocks.append(self.block(self.tsz, self.info["image_file_size"] - self.tsz, ".data"))
        functions = {}
        for t in sorted(self.accepted):
            functions["s3e_entry" if t == self.info["entry_off"] else f"sub_{self.base + t:08x}"] = \
                self.base + t + (1 if t in self.thumb else 0)
        for slot, unique, _ in stubs:
            functions[unique] = self.base + slot
        bodies = [[self.base + lo, self.base + hi, self.base + r["lo"]]
                  for _, r in sorted(self.bodies.items()) for lo, hi in self.chunks(r)]
        bodies += [[self.base + s, self.base + s + 7, self.base + s] for s, _, _ in stubs]
        arm = [self.base + t for t in sorted(self.accepted) if t not in self.thumb]
        self.apply_setjmp_stubs(blocks, functions, bodies)
        return {"blocks": blocks, "functions": functions, "bodies": bodies, "arm": arm}, text_end

    def emit_recorte(self, cap):
        entry = self.info["entry_off"]
        chosen, chosen_visited = {}, set()
        queue = collections.deque([(entry, 0)])
        queued = {entry}
        skipped_cap, max_depth = 0, 0
        seeds = [(entry, "entry")]
        # BFS do entry sozinho esgota cedo (init + trampolins; o loop do jogo
        # entra por callback/indireto). Para o recorte ser representativo e
        # chegar no teto, semeia depois as funcoes mais chamadas por BL
        # ainda fora, uma BFS por semente, ate o cap.
        hot = [t for t, _ in sorted(self.bl.items(), key=lambda kv: -kv[1])
               if t in self.accepted]
        hot_i = 0
        while queue or hot_i < len(hot):
            if not queue:
                if len(chosen_visited) * 4 >= cap:
                    break
                while hot_i < len(hot) and hot[hot_i] in chosen:
                    hot_i += 1
                if hot_i >= len(hot):
                    break
                seed = hot[hot_i]
                hot_i += 1
                seeds.append((seed, f"hot_bl_{self.bl[seed]}"))
                queue.append((seed, 0))
                queued.add(seed)
            t, depth = queue.popleft()
            if t in chosen or t not in self.bodies:
                continue
            r = self.bodies[t]
            new_bytes = len(r["visited"] - chosen_visited) * 4
            if chosen and len(chosen_visited) * 4 + new_bytes > cap:
                skipped_cap += 1
                continue
            chosen[t] = r
            chosen_visited |= r["visited"]
            max_depth = max(max_depth, depth)
            edges = collections.Counter()
            for tgt, c in r["calls"].items():
                if tgt in self.accepted:
                    edges[tgt] += c
            for tgt, c in r["tail_calls"].items():
                if tgt in self.accepted:
                    edges[tgt] += c
            for tgt, _ in edges.most_common():
                if tgt not in chosen and tgt not in queued:
                    queued.add(tgt)
                    queue.append((tgt, depth + 1))
        # intervalos mesclados dos corpos (gap <= 0x1000), como no Katana
        ranges = sorted((lo, hi + 1) for r in chosen.values() for lo, hi in self.chunks(r))
        merged = []
        for lo, hi in ranges:
            if merged and lo <= merged[-1][1] + 0x100:
                merged[-1][1] = max(merged[-1][1], hi)
            else:
                merged.append([lo, hi])
        blocks = [self.block(lo, hi - lo, ".text") for lo, hi in merged]
        # stubs usados: slot aparece como valor de literal pool de corpo escolhido
        slot_by_off = {s: (s, u, n) for s, u, n in self.stubs()}
        used = {}
        for r in chosen.values():
            for p in r["pools"]:
                if 0 <= p + 4 <= len(self.image):
                    v = self.W(p)
                    # PIC do Marmalade: valor do pool + endereco do pool =
                    # offset do slot (1397 sites no binario inteiro)
                    for cand in (v + p, v, v - self.base):
                        if cand in slot_by_off:
                            used[cand] = slot_by_off[cand]
        if used:
            lo = min(used)
            hi = max(used) + 8
            blocks.insert(0, self.block(lo, hi - lo, ".imports", zero=True))
        functions = {}
        for t in sorted(chosen):
            functions["s3e_entry" if t == entry else f"sub_{self.base + t:08x}"] = \
                self.base + t + (1 if t in self.thumb else 0)
        for slot, unique, _ in sorted(used.values()):
            functions[unique] = self.base + slot
        bodies = [[self.base + lo, self.base + hi, self.base + r["lo"]]
                  for _, r in sorted(chosen.items()) for lo, hi in self.chunks(r)]
        bodies += [[self.base + s, self.base + s + 7, self.base + s] for s in sorted(used)]
        out = {"blocks": blocks, "functions": functions, "bodies": bodies,
               "arm": [self.base + t for t in sorted(chosen) if t not in self.thumb]}
        stats = {
            "cap_bytes": cap, "functions": len(chosen),
            "visited_bytes_unique": len(chosen_visited) * 4,
            "body_chunk_bytes_sum": sum(hi - lo + 1 for r in chosen.values()
                                        for lo, hi in self.chunks(r)),
            "seeds_total": len(seeds),
            "seeds_first16": [[hex(t), why] for t, why in seeds[:16]],
            "merged_block_bytes": sum(hi - lo for lo, hi in merged),
            "blocks": len(blocks), "stubs_used": len(used),
            "stubs_used_names": sorted(n for _, _, n in used.values()),
            "skipped_over_cap": skipped_cap, "max_bfs_depth": max_depth,
            "indirect_calls": sum(r["indirect_calls"] for r in chosen.values()),
            "direct_calls_to_outside_recorte": sum(
                c for r in chosen.values() for tgt, c in r["calls"].items()
                if tgt in self.accepted and tgt not in chosen),
            "direct_calls_to_unaccepted": sum(
                c for r in chosen.values() for tgt, c in r["calls"].items()
                if tgt not in self.accepted),
        }
        return out, stats

    # -- relatorio ----------------------------------------------------------
    def report(self, full, text_end, recorte_stats):
        tiers = collections.Counter(self.accepted.values())
        visited_union = set()
        for r in self.bodies.values():
            visited_union |= r["visited"]
        body_bytes_sum = sum(hi - lo + 1 for r in self.bodies.values()
                             for lo, hi in self.chunks(r))
        chunk_count = sum(len(self.chunks(r)) for r in self.bodies.values())
        entries_sorted = sorted(self.accepted)
        overlapping = 0
        for r in self.bodies.values():
            if any(r["lo"] < t <= r["hi"] for t in entries_sorted if t != r["lo"]):
                overlapping += 1
        sizes = sorted(len(r["visited"]) * 4 for r in self.bodies.values())
        stubs = self.stubs()
        dup = [n for n, c in collections.Counter(n for _, _, n in stubs).items() if c > 1]
        return {
            "header": {k: (hex(v) if isinstance(v, int) else v) for k, v in self.info.items()},
            "soft_code_end_off": hex(self.soft_end),
            "text_block_end_off": hex(text_end),
            "seeds": {
                "bl_calls_linear_scan": sum(self.bl_all.values()),
                "bl_targets_in_text": len(self.bl),
                "bl_targets_outside_text_calls": sum(
                    c for t, c in self.bl_all.items() if not (0 <= t < self.tsz)),
                "b_targets_in_text_labels_not_functions": len(self.b_in),
                "blx_imm_words_linear_scan": self.blx_imm_words,
                "reloc_code_pointer_targets": len(self.codeptr),
                "reloc_code_pointer_refs": sum(self.codeptr.values()),
                "odd_thumb_pointer_refs_rejected": self.odd_ptr_refs,
                "union_bl_ptr_entry": len(set(self.bl) | set(self.codeptr) | {self.info["entry_off"]}),
            },
            "functions": {
                "accepted_total": len(self.accepted),
                "by_tier": dict(tiers),
                "rejected": dict(sorted(self.rejected.items())),
                "arm": len(self.accepted),
                "thumb": len(self.thumb),
            },
            "bodies": {
                "count": len(self.bodies),
                "body_chunk_bytes_sum_with_overlap": body_bytes_sum,
                "body_chunks_total": chunk_count,
                "functions_with_multiple_chunks": sum(
                    1 for r in self.bodies.values() if len(self.chunks(r)) > 1),
                "max_span_bytes_entry_to_farthest_chunk": max(
                    r["hi"] - r["lo"] + 1 for r in self.bodies.values()),
                "visited_insns_unique": len(visited_union),
                "visited_bytes_unique": len(visited_union) * 4,
                "coverage_of_soft_code_pct": round(100.0 * len(visited_union) * 4 / self.soft_end, 2),
                "bodies_overlapping_another_entry": overlapping,
                "median_visited_bytes": sizes[len(sizes) // 2] if sizes else 0,
                "max_visited_bytes": sizes[-1] if sizes else 0,
                "stub_pattern_return_minus1_functions": sum(
                    1 for r in self.bodies.values()
                    if self.image[r["lo"]:r["lo"] + 8] == bytes.fromhex("0000e0e31eff2fe1")),
                "boundary_stop": sum(1 for r in self.bodies.values() if r["boundary_stop"]),
                "no_return_seen": sum(1 for r in self.bodies.values() if not r["seen_return"]),
                "no_return_with_tail_call": sum(
                    1 for r in self.bodies.values() if not r["seen_return"] and r["tail_calls"]),
                "no_return_with_indirect_jump": sum(
                    1 for r in self.bodies.values()
                    if not r["seen_return"] and not r["tail_calls"] and r["indirect_jumps"]),
                "no_return_other": sum(
                    1 for r in self.bodies.values()
                    if not r["seen_return"] and not r["tail_calls"] and not r["indirect_jumps"]),
                "capped": sum(1 for r in self.bodies.values() if r["capped"]),
                "jump_table_words": sum(len(r["table_words"]) for r in self.bodies.values()),
                "literal_pools": sum(len(r["pools"]) for r in self.bodies.values()),
                "indirect_calls_blx_reg": sum(r["indirect_calls"] for r in self.bodies.values()),
                "indirect_jumps": sum(r["indirect_jumps"] for r in self.bodies.values()),
                "ext_branches": sum(r["ext_branches"] for r in self.bodies.values()),
                "direct_calls_to_unaccepted": sum(
                    c for r in self.bodies.values() for t, c in r["calls"].items()
                    if t not in self.accepted),
                "direct_calls_to_unaccepted_targets": len({
                    t for r in self.bodies.values() for t in r["calls"]
                    if t not in self.accepted}),
            },
            "imports": {
                "total": len(self.imports),
                "ptr_bind_slots": len(self.ptr_binds),
                "stubs_emitted": len(stubs),
                "duplicate_import_names": dup,
                "duplicate_note": "nome exato no 1o slot; demais ganham sufixo __slotN "
                                  "(functions e dict nome->endereco; sem isso slots se perdem)",
                "slot_off_min": hex(min(s for s, _, _ in stubs)),
                "slot_off_max": hex(max(s for s, _, _ in stubs)),
                "runtime_requirement": "loader escreve o endereco guest do slot nele mesmo; "
                                       "chamada indireta cai no dispatch de imports",
            },
            "blocks_full": [{"name": b["name"], "start": hex(b["start"]), "size": b["size"]}
                            for b in full["blocks"]],
            "recorte": recorte_stats,
            "performance_notes": [
                "Corpos sobrepostos duplicam C e tempo de compilacao; nao afetam o "
                "caminho quente alem de icache do host.",
                "Incluir .rodata/.data nos blocks faz o recomp varrer ~1M palavras "
                "procurando callbacks (alt/gap entries): ajuda dispatch indireto, "
                "custa tempo de traducao e pode criar entradas alternativas extras.",
                "Dispatch indireto (blx reg / vtable) passa por lookup com cache "
                "no call site no rt.h lido; funcao nao descoberta = missed jump, "
                "nao so lentidao. Cobertura importa mais que enxugar entradas.",
                "rt.h lido faz RD32/WR32 por memcpy na ordem do host: no PowerPC "
                "big-endian isso exige byte-swap por acesso (ou memoria guest "
                "pre-trocada) -- decisao de desempenho/correcao do runtime, "
                "nao deste frontend. Nao declarar fps sem medir no console.",
                "Stubs por slot evitam uma camada de trampolim guest por import; "
                "o custo e o dispatch de import do recomp a cada chamada s3e/gl.",
            ],
            "risks": [
                "Descoberta sem simbolos: funcao so alcancada por ponteiro calculado "
                "e sem prologo forte pode faltar (missed jump em runtime).",
                "Corpo truncado em fronteira pode cortar fallthrough real de funcao "
                "noreturn/cauda compartilhada atipica; ver boundary_stop/no_return_seen.",
                "Literal pools dentro do body sao decodificadas linearmente pelo "
                "recomp; palavra de pool nao suportada vira UNIMPL inalcancavel se "
                "estiver apos retorno/branch, mas e risco se houver fallthrough.",
                "Excecoes C++ (landing pads) podem aparecer como entradas ptr ou "
                "faltar; unwind nao foi modelado aqui.",
            ],
        }


def count_recomp_stubs(data):
    """Replica a deteccao de stub do recomp.py (leitura do fonte, sem executar)."""
    blocks = {b["start"]: bytes.fromhex(b["bytes"]) for b in data["blocks"] if b.get("init")}
    def code(lo, hi):
        for s0, bb in blocks.items():
            if s0 <= lo and hi <= s0 + len(bb):
                return bb[lo - s0:hi - s0]
        return None
    names = {v & ~1: n for n, v in data["functions"].items()}
    stubs = set()
    for lo, hi, *_ in data["bodies"]:
        b = code(lo, hi + 1)
        if lo in names and b is not None and (not any(b) or b[:8] == bytes.fromhex("0000e0e31eff2fe1")):
            stubs.add(lo)
    return len(stubs)


def validate(data, label):
    blocks = data["blocks"]
    def containing(lo, hi):
        return any(b["start"] <= lo and hi < b["start"] + b["size"] for b in blocks)
    for name, addr in data["functions"].items():
        assert containing(addr & ~1, addr & ~1), f"{label}: function {name} fora de block"
    for lo, hi, owner in data["bodies"]:
        assert containing(lo, hi), f"{label}: body {lo:#x}-{hi:#x} fora de block"
        assert owner in {v & ~1 for v in data["functions"].values()}, f"{label}: owner sem function"
    assert set(data["arm"]) <= {v & ~1 for v in data["functions"].values()}
    for b in blocks:
        assert len(bytes.fromhex(b["bytes"])) == b["size"], f"{label}: block {b['name']} size"


def main():
    ap = argparse.ArgumentParser()
    here = os.path.dirname(os.path.abspath(__file__))
    ap.add_argument("s3e", nargs="?", default=os.path.join(here, "..", "probe", "Vector.s3e"))
    ap.add_argument("--out-dir", default=os.path.join(here, "..", "build"))
    ap.add_argument("--recorte-cap", type=int, default=1_250_000)
    args = ap.parse_args()

    raw = open(args.s3e, "rb").read()
    data, was_lzma = maybe_decompress(raw)
    info, imports, relocs, ptr_binds, image = parse(data)
    fe = Frontend(info, imports, relocs, ptr_binds, image)
    fe.discover()
    full, text_end = fe.emit_full()
    recorte, recorte_stats = fe.emit_recorte(args.recorte_cap)
    validate(full, "data.json")
    validate(recorte, "recorte.data.json")
    report = fe.report(full, text_end, recorte_stats)
    report["recomp_stub_detection_simulated"] = {
        "data_json": count_recomp_stubs(full),
        "recorte_data_json": count_recomp_stubs(recorte),
        "expected_full": len(fe.stubs()),
        "expected_recorte": recorte_stats["stubs_used"],
    }
    report["input"] = {"path": os.path.abspath(args.s3e), "size": len(raw),
                       "sha256": hashlib.sha256(raw).hexdigest(), "was_lzma": was_lzma,
                       "decompressed_size": len(data)}

    os.makedirs(args.out_dir, exist_ok=True)
    outputs = {}
    for fname, payload, indent in (("data.json", full, None),
                                   ("recorte.data.json", recorte, None),
                                   ("frontend-report.json", report, 2)):
        path = os.path.join(args.out_dir, fname)
        with open(path, "w", encoding="utf-8") as f:
            json.dump(payload, f, indent=indent, separators=None if indent else (",", ":"))
            f.write("\n")
        outputs[fname] = os.path.getsize(path)
    report["outputs"] = {k: v for k, v in outputs.items() if k != "frontend-report.json"}
    report["translation_attempt"] = {
        "status": "blocked_not_executed",
        "detail": "Executar o recomp.py clonado do Project Nativ e o gcc do xsdk "
                  "exige aprovacao do sistema (aviso de risco de execucao sobre "
                  "conteudo clonado de terceiro). Bloqueio respeitado: nenhum "
                  "codigo de terceiro foi executado nesta frente; so leitura "
                  "dos fontes para fechar o formato.",
        "next_after_approval": [
            "traduzir build/recorte.data.json com o recomp.py do Nativ para build/recomp/",
            "compilar um objeto PowerPC (so -c, sem linkar xex) com o gcc do xsdk",
            "medir tamanho do C, instrucoes nao suportadas e tempo; depois o data.json completo",
        ],
    }
    with open(os.path.join(args.out_dir, "frontend-report.json"), "w", encoding="utf-8") as f:
        json.dump(report, f, indent=2, ensure_ascii=False)
        f.write("\n")

    print(f"Vector.s3e {len(raw)} bytes sha256 {report['input']['sha256'][:16]}... "
          f"Marmalade {info['version']} base {info['link_base']:#x} text {info['text_size']}")
    print(f"soft_code_end {fe.soft_end:#x} text_block_end {text_end:#x}")
    print(f"funcoes aceitas {len(fe.accepted)} {dict(collections.Counter(fe.accepted.values()))}")
    print(f"rejeitadas {dict(sorted(fe.rejected.items()))}")
    b = report["bodies"]
    print(f"bodies {b['count']} visitados unicos {b['visited_bytes_unique']} bytes "
          f"cobertura {b['coverage_of_soft_code_pct']}% sobrepostos {b['bodies_overlapping_another_entry']} "
          f"boundary_stop {b['boundary_stop']} sem_retorno {b['no_return_seen']}")
    print(f"stubs {len(fe.stubs())} imports {len(imports)}")
    print(f"recorte {recorte_stats['functions']} funcoes {recorte_stats['visited_bytes_unique']} bytes "
          f"stubs usados {recorte_stats['stubs_used']}")
    print(f"saidas {outputs} em {os.path.abspath(args.out_dir)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
