#!/usr/bin/env python3
"""
Generates universal multi-DLL proxy export tables, .def files, and MASM thunks
for both x64 and x86 targets by parsing Windows System32 DLL export directories
using only Python's standard library (struct + os).
"""

import os
import struct
import sys

TARGET_DLLS = [
    "version.dll",
    "winmm.dll",
    "dinput8.dll",
    "dxgi.dll",
    "xinput1_3.dll",
    "xinput1_4.dll",
    "xinput9_1_0.dll",
    "dsound.dll",
    "msimg32.dll",
]

EXCLUDED_EXPORTS = {
    "DllMain",
}

PRIVATE_EXPORTS = {
    "DllCanUnloadNow",
    "DllGetClassObject",
    "DllInitialize",
    "DllRegisterServer",
    "DllUnregisterServer",
}

NAMED_ORDINAL_BASE = 200
MAX_ORDINAL_ONLY = 199


def rva_to_offset(rva: int, sections: list[tuple[int, int, int, int]]) -> int | None:
    for vaddr, vsize, raw_ptr, raw_size in sections:
        span = max(vsize, raw_size)
        if vaddr <= rva < vaddr + span:
            off = raw_ptr + (rva - vaddr)
            return off
    return None


def read_cstring(data: bytes, offset: int) -> str:
    end = data.find(b"\x00", offset)
    if end < 0:
        return ""
    return data[offset:end].decode("ascii", errors="ignore")


def parse_pe_exports(dll_path: str) -> tuple[list[str], set[int]]:
    with open(dll_path, "rb") as f:
        data = f.read()

    if len(data) < 0x40 or data[:2] != b"MZ":
        raise RuntimeError(f"Invalid DOS header in {dll_path}")

    pe_off = struct.unpack_from("<I", data, 0x3C)[0]
    if data[pe_off:pe_off + 4] != b"PE\x00\x00":
        raise RuntimeError(f"Invalid PE signature in {dll_path}")

    coff_off = pe_off + 4
    _machine, num_sections, _ts, _sym, _nsym, opt_size, _chars = struct.unpack_from("<HHIIIHH", data, coff_off)
    opt_off = coff_off + 20
    magic = struct.unpack_from("<H", data, opt_off)[0]
    if magic == 0x20B:  # PE32+
        export_dir_rva, export_dir_size = struct.unpack_from("<II", data, opt_off + 112)
    elif magic == 0x10B:  # PE32
        export_dir_rva, export_dir_size = struct.unpack_from("<II", data, opt_off + 96)
    else:
        raise RuntimeError(f"Unknown PE optional header magic 0x{magic:X} in {dll_path}")

    if export_dir_rva == 0 or export_dir_size == 0:
        return [], set()

    sec_off = opt_off + opt_size
    sections = []
    for i in range(num_sections):
        entry = sec_off + i * 40
        _name, vsize, vaddr, raw_size, raw_ptr = struct.unpack_from("<8sIIII", data, entry)
        sections.append((vaddr, vsize, raw_ptr, raw_size))

    exp_off = rva_to_offset(export_dir_rva, sections)
    if exp_off is None:
        return [], set()

    (
        _flags,
        _td,
        _maj,
        _min,
        _name_rva,
        ord_base,
        num_funcs,
        num_names,
        addr_funcs_rva,
        addr_names_rva,
        addr_ords_rva,
    ) = struct.unpack_from("<IIHHIIIIIII", data, exp_off)

    names_off = rva_to_offset(addr_names_rva, sections)
    ords_off = rva_to_offset(addr_ords_rva, sections)
    funcs_off = rva_to_offset(addr_funcs_rva, sections)

    named_exports: list[str] = []
    named_func_indices: set[int] = set()

    if names_off is not None and ords_off is not None:
        for i in range(num_names):
            name_rva = struct.unpack_from("<I", data, names_off + i * 4)[0]
            func_idx = struct.unpack_from("<H", data, ords_off + i * 2)[0]
            name_file_off = rva_to_offset(name_rva, sections)
            if name_file_off is not None:
                name = read_cstring(data, name_file_off)
                if name and name not in EXCLUDED_EXPORTS:
                    named_exports.append(name)
                    named_func_indices.add(func_idx)

    ordinal_only: set[int] = set()
    if funcs_off is not None:
        for idx in range(num_funcs):
            func_rva = struct.unpack_from("<I", data, funcs_off + idx * 4)[0]
            if func_rva != 0 and idx not in named_func_indices:
                ordinal_only.add(ord_base + idx)

    return named_exports, ordinal_only


def main() -> int:
    repo_root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    out_dir = os.path.join(repo_root, "src", "generated")
    os.makedirs(out_dir, exist_ok=True)

    sys32 = os.path.join(os.environ.get("SystemRoot", r"C:\Windows"), "System32")

    all_names: set[str] = set()
    all_ordinals: set[int] = set()
    for dll in TARGET_DLLS:
        path = os.path.join(sys32, dll)
        if not os.path.exists(path):
            print(f"[gen_proxy] Warning: missing {path}", file=sys.stderr)
            continue
        names, ords = parse_pe_exports(path)
        all_names.update(names)
        all_ordinals.update(ords)
        print(f"[gen_proxy] {dll}: {len(names)} named, {len(ords)} ordinal-only")

    sorted_names = sorted(all_names)
    total_slots = NAMED_ORDINAL_BASE + len(sorted_names)

    # 1. proxy_table.inc
    inc_path = os.path.join(out_dir, "proxy_table.inc")
    with open(inc_path, "w", encoding="utf-8", newline="\n") as f:
        f.write("// Auto-generated by tools/gen_proxy.py. Do not edit manually.\n")
        f.write("#pragma once\n\n")
        f.write(f"constexpr uint32_t kProxyOrdinalMax = {MAX_ORDINAL_ONLY};\n")
        f.write(f"constexpr uint32_t kProxyNamedBase = {NAMED_ORDINAL_BASE};\n")
        f.write(f"constexpr uint32_t kProxyNamedCount = {len(sorted_names)};\n")
        f.write(f"constexpr uint32_t kProxyTotalSlots = {total_slots};\n\n")
        f.write("inline const char* const kProxyNamedExports[kProxyNamedCount] = {\n")
        for idx, name in enumerate(sorted_names):
            escaped = name.replace("\\", "\\\\").replace('"', '\\"')
            f.write(f'    "{escaped}", // slot {NAMED_ORDINAL_BASE + idx}\n')
        f.write("};\n")

    # 2. proxy_x64.def & proxy_x86.def
    for arch in ["x64", "x86"]:
        def_path = os.path.join(out_dir, f"proxy_{arch}.def")
        with open(def_path, "w", encoding="utf-8", newline="\n") as f:
            f.write("; Auto-generated by tools/gen_proxy.py. Do not edit manually.\n")
            f.write("EXPORTS\n")
            for ord_num in range(1, MAX_ORDINAL_ONLY + 1):
                f.write(f"    TML_Ord_{ord_num} = TML_Ord_{ord_num} @{ord_num} NONAME\n")
            for idx, name in enumerate(sorted_names):
                ord_num = NAMED_ORDINAL_BASE + idx
                if name in PRIVATE_EXPORTS:
                    f.write(f"    {name} = TML_Named_{idx} PRIVATE\n")
                else:
                    f.write(f"    {name} = TML_Named_{idx} @{ord_num}\n")

    # 3. proxy_exports_x64.asm
    asm64_path = os.path.join(out_dir, "proxy_exports_x64.asm")
    with open(asm64_path, "w", encoding="utf-8", newline="\n") as f:
        f.write("; Auto-generated by tools/gen_proxy.py. Do not edit manually.\n")
        f.write("EXTERN g_proxyProcs:QWORD\n")
        f.write("EXTERN ResolveProxyExport:PROC\n\n")
        f.write(".code\n\n")
        f.write("TML_ProxyZeroFallback PROC\n")
        f.write("    xor eax, eax\n")
        f.write("    ret\n")
        f.write("TML_ProxyZeroFallback ENDP\n\n")
        f.write("; Input: eax = slot index. Preserves all volatile registers and XMM0..XMM3.\n")
        f.write("TML_LazyResolveDispatch PROC\n")
        f.write("    push rcx\n")
        f.write("    push rdx\n")
        f.write("    push r8\n")
        f.write("    push r9\n")
        f.write("    push r10\n")
        f.write("    push r11\n")
        f.write("    ; Entry had RSP % 16 == 8; 6 pushes -> RSP % 16 == 8; sub 0x68 -> RSP % 16 == 0\n")
        f.write("    sub rsp, 68h\n")
        f.write("    movups xmmword ptr [rsp+20h], xmm0\n")
        f.write("    movups xmmword ptr [rsp+30h], xmm1\n")
        f.write("    movups xmmword ptr [rsp+40h], xmm2\n")
        f.write("    movups xmmword ptr [rsp+50h], xmm3\n")
        f.write("    mov ecx, eax\n")
        f.write("    call ResolveProxyExport\n")
        f.write("    test rax, rax\n")
        f.write("    jnz @F\n")
        f.write("    lea rax, TML_ProxyZeroFallback\n")
        f.write("@@:\n")
        f.write("    movups xmm0, xmmword ptr [rsp+20h]\n")
        f.write("    movups xmm1, xmmword ptr [rsp+30h]\n")
        f.write("    movups xmm2, xmmword ptr [rsp+40h]\n")
        f.write("    movups xmm3, xmmword ptr [rsp+50h]\n")
        f.write("    add rsp, 68h\n")
        f.write("    pop r11\n")
        f.write("    pop r10\n")
        f.write("    pop r9\n")
        f.write("    pop r8\n")
        f.write("    pop rdx\n")
        f.write("    pop rcx\n")
        f.write("    jmp rax\n")
        f.write("TML_LazyResolveDispatch ENDP\n\n")

        def write_x64_stub(sym: str, slot: int) -> None:
            off = slot * 8
            f.write(f"PUBLIC {sym}\n")
            f.write(f"{sym} PROC\n")
            f.write(f"    mov rax, qword ptr [g_proxyProcs + {off}]\n")
            f.write("    test rax, rax\n")
            f.write("    jz @F\n")
            f.write("    jmp rax\n")
            f.write("@@:\n")
            f.write(f"    mov eax, {slot}\n")
            f.write("    jmp TML_LazyResolveDispatch\n")
            f.write(f"{sym} ENDP\n\n")

        for ord_num in range(1, MAX_ORDINAL_ONLY + 1):
            write_x64_stub(f"TML_Ord_{ord_num}", ord_num)
        for idx in range(len(sorted_names)):
            write_x64_stub(f"TML_Named_{idx}", NAMED_ORDINAL_BASE + idx)

        f.write("END\n")

    # 4. proxy_exports_x86.asm
    asm86_path = os.path.join(out_dir, "proxy_exports_x86.asm")
    with open(asm86_path, "w", encoding="utf-8", newline="\n") as f:
        f.write("; Auto-generated by tools/gen_proxy.py. Do not edit manually.\n")
        f.write(".686p\n")
        f.write(".xmm\n")
        f.write(".model flat, c\n\n")
        f.write("EXTERN g_proxyProcs:DWORD\n")
        f.write("EXTERN ResolveProxyExport:PROC\n\n")
        f.write(".code\n\n")
        f.write("TML_ProxyZeroFallback PROC\n")
        f.write("    xor eax, eax\n")
        f.write("    ret\n")
        f.write("TML_ProxyZeroFallback ENDP\n\n")
        f.write("; Input: on stack [esp+4] = slot index (pushed by stub).\n")
        f.write("; Wait - pushing slot would shift [esp] return address! Instead pass slot in EAX via stack-free jump,\n")
        f.write("; wait: fast path needs EAX untouched for fastcall/thiscall? Fast path only uses EAX if needed, wait:\n")
        f.write("; In x86 stdcall/cdecl/thiscall/fastcall: EAX is ALWAYS caller-saved, ECX/EDX may hold fastcall/thiscall args!\n")
        f.write("; Wait: what about custom return-value or fastcall? EAX is NEVER an incoming argument in cdecl/stdcall/thiscall/fastcall!\n")
        f.write("; So fast path checking g_proxyProcs via EAX is 100% safe for all standard x86 ABIs, and slow path preserves EAX, ECX, EDX, XMM0..XMM3!\n")
        f.write("TML_LazyResolveDispatch PROC\n")
        f.write("    ; EAX = slot index. Reserve 4 bytes at [esp] for resolved target after restoring regs.\n")
        f.write("    push eax\n")
        f.write("    pushfd\n")
        f.write("    push ecx\n")
        f.write("    push edx\n")
        f.write("    sub esp, 40h\n")
        f.write("    movups xmmword ptr [esp+00h], xmm0\n")
        f.write("    movups xmmword ptr [esp+10h], xmm1\n")
        f.write("    movups xmmword ptr [esp+20h], xmm2\n")
        f.write("    movups xmmword ptr [esp+30h], xmm3\n")
        f.write("    push eax\n")
        f.write("    call ResolveProxyExport\n")
        f.write("    add esp, 4\n")
        f.write("    test eax, eax\n")
        f.write("    jnz @F\n")
        f.write("    mov eax, offset TML_ProxyZeroFallback\n")
        f.write("@@:\n")
        f.write("    mov dword ptr [esp+4Ch], eax ; overwrite saved slot slot -> target addr\n")
        f.write("    movups xmm0, xmmword ptr [esp+00h]\n")
        f.write("    movups xmm1, xmmword ptr [esp+10h]\n")
        f.write("    movups xmm2, xmmword ptr [esp+20h]\n")
        f.write("    movups xmm3, xmmword ptr [esp+30h]\n")
        f.write("    add esp, 40h\n")
        f.write("    pop edx\n")
        f.write("    pop ecx\n")
        f.write("    popfd\n")
        f.write("    ret ; pops target address and jumps cleanly with zero register/stack clobbering!\n")
        f.write("TML_LazyResolveDispatch ENDP\n\n")

        def write_x86_stub(sym: str, slot: int) -> None:
            off = slot * 4
            f.write(f"PUBLIC {sym}\n")
            f.write(f"{sym} PROC\n")
            f.write(f"    mov eax, dword ptr [g_proxyProcs + {off}]\n")
            f.write("    test eax, eax\n")
            f.write("    jz @F\n")
            f.write("    jmp eax\n")
            f.write("@@:\n")
            f.write(f"    mov eax, {slot}\n")
            f.write("    jmp TML_LazyResolveDispatch\n")
            f.write(f"{sym} ENDP\n\n")

        for ord_num in range(1, MAX_ORDINAL_ONLY + 1):
            write_x86_stub(f"TML_Ord_{ord_num}", ord_num)
        for idx in range(len(sorted_names)):
            write_x86_stub(f"TML_Named_{idx}", NAMED_ORDINAL_BASE + idx)

        f.write("END\n")

    print(f"[gen_proxy] Generated {len(sorted_names)} named exports + {MAX_ORDINAL_ONLY} ordinal slots (total={total_slots}).")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
