#!/usr/bin/env python3
"""Extrai .dz (DTRZ) do Vector p/ pasta extraido/ do pacote leve2.
Formato: DTRZ u16 count, nomes NUL, tabela count*6, u16 1, u16 count,
entradas count*16 (offset, tamanho original, idem, 512), streams
LZMA-alone por arquivo. Uso: extrair_dz.py saida/ arquivo.dz..."""
import struct, lzma, sys, os
out = sys.argv[1]; os.makedirs(out, exist_ok=True)
for fn in sys.argv[2:]:
    d = open(fn, 'rb').read()
    assert d[:4] == b'DTRZ', fn
    count = struct.unpack('<H', d[4:6])[0]; pos = 9; names = []
    for _ in range(count):
        e = d.index(b'\0', pos); names.append(d[pos:e].decode()); pos = e + 1
    pos += count * 6 + 4
    entries = [struct.unpack('<IIII', d[pos+i*16:pos+i*16+16])
               for i in range(count)]
    for i, ((off, unc, _u2, _blk), name) in enumerate(zip(entries, names)):
        end = entries[i+1][0] if i + 1 < count else len(d)
        data = lzma.decompress(d[off:end], format=lzma.FORMAT_ALONE)
        assert len(data) == unc, (fn, name)
        with open(os.path.join(out, os.path.basename(name)), 'wb') as f:
            f.write(data)
    print(fn, count, 'arquivos')
