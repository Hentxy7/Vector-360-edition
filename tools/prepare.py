#!/usr/bin/env python3
"""Preparador automatico do Vector360.

Uso:
    python3 prepare.py caminho/do/Vector-1.2.1.apk [pasta_saida]

Extrai os assets da SUA copia do Vector antigo 1.2.1
(versionCode 5000103, Marmalade) para a pasta Vector360/, pronta
para copiar para o USB/HD do Xbox 360 desbloqueado (RGH/JTAG).
Nenhum arquivo do jogo acompanha este repositorio: tudo vem do
seu APK. Se houver um default.xex ao lado deste script (ou na
pasta atual), ele e copiado para a pasta de saida.
"""
import os
import shutil
import sys
import zipfile

EXPECTED = "assets/Vector.s3e"


def main() -> int:
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    apk = sys.argv[1]
    out = sys.argv[2] if len(sys.argv) > 2 else "Vector360"
    if not zipfile.is_zipfile(apk):
        print(f"erro: {apk} nao parece um APK (zip) valido")
        return 1
    with zipfile.ZipFile(apk) as z:
        names = z.namelist()
        if EXPECTED not in names:
            print("erro: este APK nao tem assets/Vector.s3e.")
            print("O Vector360 precisa do Vector ANTIGO 1.2.1 "
                  "(versionCode 5000103, Marmalade).")
            print("As versoes Classic/remaster (Unity) nao servem.")
            return 1
        os.makedirs(out, exist_ok=True)
        n = 0
        for name in names:
            if not name.startswith("assets/") or name.endswith("/"):
                continue
            rel = name[len("assets/"):]
            if rel == "Vector_aarch64.s3e":
                continue  # 64-bit, nao usado no 360
            dst = os.path.join(out, rel)
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            with z.open(name) as src, open(dst, "wb") as f:
                shutil.copyfileobj(src, f)
            n += 1
    os.makedirs(os.path.join(out, "save"), exist_ok=True)
    os.makedirs(os.path.join(out, "Covers"), exist_ok=True)
    for cand in ("default.xex",
                 os.path.join(os.path.dirname(os.path.abspath(__file__)),
                              "..", "default.xex")):
        if os.path.exists(cand):
            shutil.copy2(cand, os.path.join(out, "default.xex"))
            print("default.xex copiado")
            break
    else:
        print("aviso: default.xex nao encontrado; copie o da release "
              f"para {out}/")
    print(f"pronto: {n} arquivos extraidos para {out}/")
    print("Copie a pasta inteira para o USB/HD do Xbox 360 e abra "
          f"{out}/default.xex pela dashboard.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
