"""Compile cache aging configuration boundaries in C11 and C++17 (48 cases)."""
import argparse
import json
from pathlib import Path
import shutil
import subprocess


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--repo-root", type=Path, required=True)
    parser.add_argument("--out-dir", type=Path, required=True)
    args = parser.parse_args()
    include = args.repo_root.resolve() / "u380_vp/include"
    out = args.out_dir.resolve()
    out.mkdir(parents=True, exist_ok=True)
    rows = []
    for compiler, standard, suffix in (("gcc", "c11", "c"), ("g++", "c++17", "cpp")):
        cc = shutil.which(compiler)
        if not cc:
            raise RuntimeError(f"Missing host compiler: {compiler}")
        source = out / f"header.{suffix}"
        source.write_text('#include "nat_dataplane_spec_v06_3.h"\nint main(void) { return 0; }\n', encoding="utf-8")
        for ways in (1, 2, 4, 8):
            for epoch in (None, 1, 8, 255, 0, 256):
                tag = f"{compiler.replace('+', 'p')}_w{ways}_e{epoch}"
                command = [cc, f"-std={standard}", "-Wall", "-Wextra", "-Werror",
                           "-I", str(include), f"-DNAT_SW_ELEPHANT_WAYS={ways}U"]
                if epoch is not None:
                    command.append(f"-DNAT_SW_CACHE_AGING_EPOCH={epoch}U")
                command.extend(["-c", str(source), "-o", str(out / f"{tag}.o")])
                proc = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
                # Keep diagnostics as bytes: Windows compilers may localize them.
                (out / f"{tag}.log").write_bytes(proc.stdout)
                expected = epoch not in (0, 256)
                rows.append(dict(compiler=compiler, ways=ways, epoch=epoch,
                                 expected_compile=expected, compile_exit=proc.returncode,
                                 ok=(proc.returncode == 0) == expected))
    (out / "summary.json").write_text(json.dumps(rows, indent=2) + "\n", encoding="utf-8")
    failures = sum(not row["ok"] for row in rows)
    print(f"Cache configuration: {len(rows) - failures}/{len(rows)} PASS")
    return int(failures != 0)


if __name__ == "__main__":
    raise SystemExit(main())
