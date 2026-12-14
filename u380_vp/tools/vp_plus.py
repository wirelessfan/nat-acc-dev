"""Prepare a pinned, project-local RISC-V VP++ RV32 core for SystemC."""
import hashlib
import os
from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory

import sys
sys.path.insert(0, str(Path(__file__).resolve().parent))
from build_vp import BUILD

REVISION = "89f0c8e2d34b060229514e9f36d441ced1f35774"
SOURCE = f"riscv-vp-plusplus-{REVISION}/vp/src"
BOOST = "mingw-w64-ucrt-x86_64-boost-1.92.0-4-any.pkg.tar.zst"


def fetch(name, urls, digest):
    path = BUILD / name
    if path.is_file() and hashlib.sha256(path.read_bytes()).hexdigest() == digest:
        return path
    with TemporaryDirectory(dir=BUILD) as tmp:
        download = Path(tmp) / "download"
        for url in urls:
            result = subprocess.run(["curl", "-fsSL", "--max-time", "60", url, "-o", download])
            if result.returncode == 0 and hashlib.sha256(download.read_bytes()).hexdigest() == digest:
                path.parent.mkdir(parents=True, exist_ok=True)
                download.replace(path)
                return path
    raise RuntimeError(f"Could not download and verify {name}")


def prepare():
    BUILD.mkdir(exist_ok=True)
    archive = fetch("vp-plusplus.tar.gz",
                    [f"https://codeload.github.com/ics-jku/riscv-vp-plusplus/tar.gz/{REVISION}"],
                    "9162f3be57431bb22b43c1f907b1f8bf0e4041adf9a0ffac736fba4c36e9cbc0")
    fetch("nlohmann/json.hpp",
          ["https://raw.githubusercontent.com/nlohmann/json/v3.12.0/single_include/nlohmann/json.hpp"],
          "aaf127c04cb31c406e5b04a63f1ae89369fccde6d8fa7cdda1ed4f32dfc5de63")
    if os.name == "nt":
        boost = fetch("boost.tar.zst",
                      [f"https://{host}/mingw/ucrt64/{BOOST}" for host in
                       ("repo.msys2.org", "mirrors.tuna.tsinghua.edu.cn/msys2")],
                      "2f9935335e17f9930cba7e93a8db95bf699df2dd1c250cffe6dce89c7ea70154")
        if not (BUILD / "ucrt64/boost.ready").is_file():
            subprocess.run(["tar", "-xf", boost, "-C", BUILD, "ucrt64/include/boost",
                            "ucrt64/lib/libboost_iostreams-mt.a"], check=True)
            (BUILD / "ucrt64/boost.ready").touch()

    root = BUILD / SOURCE
    stamp = root / ".n22-adapter"
    revision = hashlib.sha256(Path(__file__).read_bytes()).hexdigest()
    if not stamp.exists() or stamp.read_text() != revision:
        subprocess.run(["tar", "-xf", archive, "-C", BUILD, SOURCE], check=True)
        adapt(root)
        stamp.write_text(revision)
    return root


def adapt(root):
    # Keep changes to upstream in this disposable source tree only.
    def replace(name, old, new):
        path = root / name
        text = path.read_text(encoding="utf-8")
        if text.count(old) != 1:
            raise RuntimeError(f"VP++ source mismatch in {name}: {old}")
        path.write_text(text.replace(old, new), encoding="utf-8", newline="\n")

    replace("core/rv32/iss.h", "#include <sys/syscall.h>", "")
    replace("core/common/fp.h", "1ul << 63", "1ULL << 63")
    replace("core/rv32/iss_ctemplate.h", "sc_core::sc_time(cycle_counter_raw_inc, sc_core::SC_PS)",
            "sc_core::sc_time::from_value(cycle_counter_raw_inc)")
    # The upstream trap handler deliberately counts faulting opcodes. N22
    # minstret must count only retired instructions, even on exception return.
    replace("core/rv32/iss_ctemplate.cpp", "ninstr++;\n\n\t\t\thandle_trap(e, last_pc);",
            "handle_trap(e, last_pc);")
    # DLM phase markers are observed inside SW. Publish prior retirements
    # before the callback, without advancing SystemC time or counting SW early.
    store_word = "lscache.store_word(addr, regs[instr.rs2()]);"
    replace("core/rv32/iss_ctemplate.cpp", store_word,
            "commit_instructions(ninstr);\n\t\t\t\t\t" + store_word)
    for bit in (32, 33):
        replace("core/common/core_defs.h", f"1l << {bit}", f"1ULL << {bit}")
    # Build only the standard RV32 ISS instantiation, omitting the GD32 variant.
    replace("core/rv32/iss_ctemplate_handle.h", "#define ISS_CT NUCLEI_ISS_BASE",
            "#if 0\n#define ISS_CT NUCLEI_ISS_BASE")
    replace("core/rv32/iss_ctemplate_handle.h", "/* cleanup */", "#endif\n/* cleanup */")
    replace("core/common/instr.cpp", '#include "trap.h"', '#include "trap.h"\n#include "n22_rve.hpp"')
    replace("core/common/instr.cpp", "return expand_compressed(*this, c_op, arch, isa_config);",
            """const auto original = *this;
    const auto op = expand_compressed(*this, c_op, arch, isa_config);
    if (invalid_rve_operand(*this, isa_config)) {
        *this = original;
        return Operation::OpId::UNDEF;
    }
    return op;""")
    replace(
        "util/common.h",
        "#define SC_NAMED_THREAD(func, name) \\\n\tSC_PROCESS_MACRO_BEGIN_         \\\n\tthis->declare_thread_process(SC_MAKE_FUNC_PTR(SC_CURRENT_USER_MODULE_TYPE, func), name) SC_PROCESS_MACRO_END_",
        "#if defined(IEEE_1666_SYSTEMC) && IEEE_1666_SYSTEMC < 202300L\n"
        "#define SC_NAMED_THREAD(func, name) do { \\\n\ttypedef std::remove_reference_t<decltype(*this)> SC_CURRENT_USER_MODULE; \\\n\tdeclare_thread_process(func##_handle, name, SC_CURRENT_USER_MODULE, func); \\\n} while (0)\n"
        "#else\n"
        "#define SC_NAMED_THREAD(func, name) \\\n\tSC_PROCESS_MACRO_BEGIN_         \\\n\tthis->declare_thread_process(SC_MAKE_FUNC_PTR(SC_CURRENT_USER_MODULE_TYPE, func), name) SC_PROCESS_MACRO_END_\n"
        "#endif",
    )
    normal = "Operation::OpId Instruction::decode_normal(Architecture arch, const RV_ISA_Config &isa_config) {"
    replace("core/common/instr.cpp", normal, normal +
            "\n    if (invalid_rve_operand(*this, isa_config)) return Operation::OpId::UNDEF;")


if __name__ == "__main__":
    print(prepare())
