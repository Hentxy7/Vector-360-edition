#!/usr/bin/env python3
"""Probe inicial do Vector antigo (Marmalade XE3U) para o port Xbox 360.

Uso: analyze_s3e.py /caminho/Vector.s3e [--json saida.json]

Lê apenas o arquivo enviado pelo usuário, sem executar código do jogo.
Formato XE3U conforme documentado no loader aberto VectorVita (MIT).
"""
import argparse
import collections
import hashlib
import json
import lzma
import struct
import sys


def u16(data, off):
    return struct.unpack_from("<H", data, off)[0]


def u32(data, off):
    return struct.unpack_from("<I", data, off)[0]


def maybe_decompress(raw):
    if raw[:4] == b"XE3U":
        return raw, False
    # LZMA "alone": props(1) + dict(4) + tamanho descomprimido u64.
    if len(raw) < 13:
        raise ValueError("arquivo curto demais para XE3U/LZMA")
    expected = struct.unpack_from("<Q", raw, 5)[0]
    out = lzma.decompress(raw, format=lzma.FORMAT_ALONE)
    if expected not in (0, 0xFFFFFFFFFFFFFFFF) and len(out) != expected:
        raise ValueError(f"LZMA descomprimiu {len(out)} bytes, esperado {expected}")
    if out[:4] != b"XE3U":
        raise ValueError("depois do LZMA não apareceu a assinatura XE3U")
    return out, True


def parse(data):
    if len(data) < 0x4C or data[:4] != b"XE3U":
        raise ValueError("assinatura XE3U não encontrada")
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
        raise ValueError("seções não terminam onde a imagem começa")
    if info["image_off"] + info["image_file_size"] > len(data):
        raise ValueError("imagem passa do fim do arquivo")
    if info["entry_off"] >= info["text_size"]:
        raise ValueError("entry fora da área de código")

    imports = []
    relocs = []
    ptr_binds = []
    bl_binds = 0
    off = info["sections_off"]
    end = off + info["sections_size"]
    while off < end:
        stype, ssize = u32(data, off), u32(data, off + 4)
        if ssize < 8 or off + ssize > end:
            raise ValueError(f"seção inválida em {off:#x}")
        p = off + 8
        if stype == 0:
            count = u16(data, p)
            s = p + 2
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
            raise ValueError(f"tipo de seção não suportado: {stype}")
        off += ssize

    image = data[info["image_off"]:info["image_off"] + info["image_file_size"]]
    config = data[info["config_off"]:info["config_off"] + info["config_size"]]
    return info, imports, relocs, ptr_binds, bl_binds, image, config


def census(info, imports, relocs, ptr_binds, image):
    groups = collections.Counter()
    for name in imports:
        if name.startswith("gl"):
            groups["gl"] += 1
        elif name.startswith("egl"):
            groups["egl"] += 1
        elif name.startswith("s3e"):
            groups["s3e"] += 1
        else:
            groups["outros"] += 1

    # Ponteiros relocados que apontam para dentro do código: sementes de
    # funções/callbacks para a descoberta de funções da tradução estática.
    text_lo = info["link_base"]
    text_hi = text_lo + info["text_size"]
    code_ptrs = []
    for off in relocs:
        if off + 4 <= len(image):
            val = u32(image, off)
            if text_lo <= val < text_hi:
                code_ptrs.append(val - text_lo)
            elif text_lo <= (val & ~1) < text_hi:
                code_ptrs.append((val & ~1) - text_lo)

    # Chamadas diretas BL/BLX imediatas em código ARM (varredura alinhada).
    bl_targets = collections.Counter()
    cond_counts = collections.Counter()
    for off in range(0, info["text_size"] - 3, 4):
        word = u32(image, off)
        cond_counts[word >> 28] += 1
        if (word >> 24) & 0x0F == 0x0B:  # BL
            imm = word & 0xFFFFFF
            if imm & 0x800000:
                imm -= 0x1000000
            target = off + 8 + (imm << 2)
            if 0 <= target < info["text_size"]:
                bl_targets[target] += 1

    bound_imports = collections.Counter(imports[idx] for _, idx in ptr_binds if idx < len(imports))
    return {
        "import_groups": dict(groups),
        "reloc_code_pointers": len(code_ptrs),
        "reloc_code_pointer_targets_unique": len(set(code_ptrs)),
        "direct_bl_targets_unique": len(bl_targets),
        "direct_bl_calls_total": sum(bl_targets.values()),
        "top_bl_targets": [{"off": hex(k), "calls": v} for k, v in bl_targets.most_common(20)],
        "bound_import_slots": len(ptr_binds),
        "bound_imports_unique": len(bound_imports),
        "entry_word": hex(u32(image, info["entry_off"])),
        "cond_always_ratio": round(cond_counts[0xE] / max(1, sum(cond_counts.values())), 4),
    }


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("s3e")
    ap.add_argument("--json")
    args = ap.parse_args()

    raw = open(args.s3e, "rb").read()
    data, was_lzma = maybe_decompress(raw)
    info, imports, relocs, ptr_binds, bl_binds, image, config = parse(data)
    report = {
        "file_size": len(raw),
        "sha256": hashlib.sha256(raw).hexdigest(),
        "was_lzma": was_lzma,
        "decompressed_size": len(data),
        "header": {k: (hex(v) if isinstance(v, int) else v) for k, v in info.items()},
        "imports_total": len(imports),
        "imports": imports,
        "relocs_total": len(relocs),
        "ptr_binds_total": len(ptr_binds),
        "bl_binds_total": bl_binds,
        "config_text": config.decode("utf-8", "replace"),
        "census": census(info, imports, relocs, ptr_binds, image),
    }

    h = report["header"]
    c = report["census"]
    print(f"Vector.s3e: {len(raw)} bytes, sha256 {report['sha256']}")
    print(f"LZMA: {'sim' if was_lzma else 'não'}; descomprimido: {len(data)} bytes")
    print(f"Marmalade: versão {info['version']} (raw {h['version_raw']}), link base {h['link_base']}")
    print(f"Código (text): {info['text_size']} bytes; imagem arquivo/memória: "
          f"{info['image_file_size']}/{info['image_mem_size']} bytes; entry +{info['entry_off']:#x} ({c['entry_word']})")
    print(f"Imports: {len(imports)} {c['import_groups']}; slots ligados: {len(ptr_binds)} "
          f"({c['bound_imports_unique']} únicos); BL binds: {bl_binds}")
    print(f"Relocações: {len(relocs)}; ponteiros p/ código: {c['reloc_code_pointers']} "
          f"({c['reloc_code_pointer_targets_unique']} alvos únicos)")
    print(f"Chamadas BL diretas: {c['direct_bl_calls_total']} para {c['direct_bl_targets_unique']} alvos")
    print("Config embutida:")
    print(report["config_text"][:2000])

    if args.json:
        with open(args.json, "w", encoding="utf-8") as f:
            json.dump(report, f, indent=2, ensure_ascii=False)
        print(f"JSON salvo em {args.json}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
