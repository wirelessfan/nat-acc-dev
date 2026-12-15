"""Build the U380 VP, including a project-local MSYS2 UCRT64 SystemC on Windows."""
import hashlib
import os
from pathlib import Path
import shutil
import sys
import subprocess
from tempfile import TemporaryDirectory

ROOT = Path(__file__).resolve().parent.parent
BUILD = ROOT / "build"
PACKAGE = "mingw-w64-ucrt-x86_64-systemc-3.0.2-1-any.pkg.tar.zst"
SHA256 = "10fba992691edd753c22e66f42ed113ece7d4a2b7d4b8778107d5b3913571e52"


def rv32_compiler():
    if os.environ.get("N22_GCC"):
        return Path(os.environ["N22_GCC"])
    andes = Path("D:/Andestech/AndeSight_STD_v542/toolchains/nds32le-elf-mculib-v5e/bin/riscv32-elf-gcc.exe")
    if andes.is_file():
        return andes
    for name in ("riscv32-elf-gcc", "riscv32-unknown-elf-gcc", "riscv64-unknown-elf-gcc"):
        compiler = shutil.which(name)
        if compiler:
            return Path(compiler)
    return None


def n22_toolchain():
    compiler = rv32_compiler()
    if not compiler:
        raise RuntimeError("Set N22_GCC to the RISC-V cross compiler")
    cpu = ["-mcpu=n22"] if "mculib-v5e" in str(compiler).lower() else []
    return compiler, [*cpu, "-march=rv32emac_zicsr_zifencei", "-mabi=ilp32e", "-mstrict-align", "-nostdlib"]


def build_driver(folder):
    compiler, flags = n22_toolchain()
    objcopy = compiler.with_name(compiler.name.replace("gcc", "objcopy"))
    elf = folder / "n22_dma.elf"
    binary = folder / "n22_dma.bin"
    subprocess.run([compiler, *flags,
                    "-Wl,-Ttext=0,-e,n22_dma,--no-relax", ROOT / "firmware/n22_dma.S",
                    "-o", elf], check=True)
    subprocess.run([objcopy, "-O", "binary", "-j", ".text", elf, binary], check=True)
    return binary


def windows_systemc():
    prefix = BUILD / "systemc-3.0.2"
    library = prefix / "systemc-static.a"
    if not library.exists():
        with TemporaryDirectory(dir=BUILD) as folder:
            work = Path(folder)
            archive = work / PACKAGE
            for mirror in ("https://repo.msys2.org", "https://mirrors.tuna.tsinghua.edu.cn/msys2"):
                url = f"{mirror}/mingw/ucrt64/{PACKAGE}"
                result = subprocess.run(["curl.exe", "-fsSL", "--max-time", "45", url, "-o", archive])
                if not result.returncode and hashlib.sha256(archive.read_bytes()).hexdigest() == SHA256:
                    break
            else:
                raise RuntimeError("Could not download and verify MSYS2 SystemC 3.0.2")
            subprocess.run(["tar", "-xf", archive, "ucrt64"], cwd=work, check=True)
            # This package mixes DLL imports and actual static objects in one archive.
            source = work / "ucrt64/lib/libsystemc.a"
            members = subprocess.check_output(["ar", "t", source], text=True).splitlines()
            objects = [name for name in members if name.endswith(".obj")]
            subprocess.run(["ar", "x", source, *objects], cwd=work, check=True)
            subprocess.run(["ar", "rcs", library.name, *objects], cwd=work, check=True)
            prefix.mkdir(exist_ok=True)
            shutil.copytree(work / "ucrt64/include", prefix / "include", dirs_exist_ok=True)
            (work / library.name).replace(library)
    return ["-G", "MinGW Makefiles", "-DCMAKE_CXX_STANDARD=20",
            "-DCMAKE_DISABLE_FIND_PACKAGE_SystemCLanguage=ON",
            "-DCMAKE_CXX_FLAGS=-DSC_ALLOW_DEPRECATED_IEEE_API",
            f"-DSYSTEMC_INCLUDE_DIR={prefix / 'include'}", f"-DSYSTEMC_LIBRARY={library}"]


def build(with_vpp=False):
    BUILD.mkdir(exist_ok=True)
    flags = windows_systemc() if os.name == "nt" else []
    binary = BUILD / ("vp-n22" if with_vpp else "vp")
    if with_vpp:
        sys.path.insert(0, str(ROOT / 'tools'))
        from vp_plus import prepare
        flags.extend(["-DCMAKE_CXX_STANDARD=20", f"-DVPPP_SRC={prepare()}"])
    subprocess.run(["cmake", "-S", ROOT, "-B", binary, "-DCMAKE_BUILD_TYPE=Release", *flags],
                   check=True)
    subprocess.run(["cmake", "--build", binary, "--parallel", "4" if with_vpp else "2"], check=True)
    return binary / ("u380_vp.exe" if os.name == "nt" else "u380_vp")


if __name__ == "__main__":
    print(build())
