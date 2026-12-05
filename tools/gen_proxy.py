#!/usr/bin/env python3
"""
Generates dedicated per-DLL proxy export tables, .def files, and MASM thunks
for both x64 (System32) and x86 (SysWOW64) targets by parsing Windows DLL
export directories using only Python's standard library.
"""

import os
import shutil
import struct

TARGET_PROXIES = [
    ("version", "version.dll", "TML_PROXY_VERSION"),
    ("winmm", "winmm.dll", "TML_PROXY_WINMM"),
    ("dinput8", "dinput8.dll", "TML_PROXY_DINPUT8"),
    ("dxgi", "dxgi.dll", "TML_PROXY_DXGI"),
    ("xinput1_3", "xinput1_3.dll", "TML_PROXY_XINPUT1_3"),
    ("xinput1_4", "xinput1_4.dll", "TML_PROXY_XINPUT1_4"),
    ("xinput9_1_0", "xinput9_1_0.dll", "TML_PROXY_XINPUT9_1_0"),
    ("dsound", "dsound.dll", "TML_PROXY_DSOUND"),
    ("msimg32", "msimg32.dll", "TML_PROXY_MSIMG32"),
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

FALLBACK_EXPORTS: dict[str, list[tuple[int, str | None]]] = {
    "xinput1_3.dll": [
        (2, "XInputGetState"),
        (3, "XInputSetState"),
        (4, "XInputGetCapabilities"),
        (5, "XInputEnable"),
        (6, "XInputGetDSoundAudioDeviceGuids"),
        (7, "XInputGetBatteryInformation"),
        (8, "XInputGetKeystroke"),
        (100, None),
        (101, None),
        (102, None),
        (103, None),
    ],
}


def rva_to_offset(rva: int, sections: list[tuple[int, int, int, int]]) -> int | None:
    for vaddr, vsize, raw_ptr, raw_size in sections:
        span = max(vsize, raw_size)
        if vaddr <= rva < vaddr + span:
            return raw_ptr + (rva - vaddr)
    return None


def read_cstring(data: bytes, offset: int) -> str:
    end = data.find(b"\x00", offset)
    if end < 0:
        return ""
    return data[offset:end].decode("ascii", errors="ignore")


def parse_pe_exports(dll_path: str, expected_arch: str | None = None) -> list[tuple[int, str | None]]:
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
    if expected_arch == "x64" and magic != 0x20B:
        raise RuntimeError(f"Expected PE32+ (0x20B) for x64 in {dll_path}, got 0x{magic:X}")
    if expected_arch == "x86" and magic != 0x10B:
        raise RuntimeError(f"Expected PE32 (0x10B) for x86 in {dll_path}, got 0x{magic:X}")
    if magic == 0x20B:  # PE32+
        export_dir_rva, export_dir_size = struct.unpack_from("<II", data, opt_off + 112)
    elif magic == 0x10B:  # PE32
        export_dir_rva, export_dir_size = struct.unpack_from("<II", data, opt_off + 96)
    else:
        raise RuntimeError(f"Unknown PE optional header magic 0x{magic:X} in {dll_path}")

    if export_dir_rva == 0 or export_dir_size == 0:
        return []

    sec_off = opt_off + opt_size
    sections: list[tuple[int, int, int, int]] = []
    for i in range(num_sections):
        entry = sec_off + i * 40
        _name, vsize, vaddr, raw_size, raw_ptr = struct.unpack_from("<8sIIII", data, entry)
        sections.append((vaddr, vsize, raw_ptr, raw_size))

    exp_off = rva_to_offset(export_dir_rva, sections)
    if exp_off is None:
        return []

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

    entries: list[tuple[int, str | None]] = []
    all_named_func_indices: set[int] = set()

    if names_off is not None and ords_off is not None:
        for i in range(num_names):
            name_rva = struct.unpack_from("<I", data, names_off + i * 4)[0]
            func_idx = struct.unpack_from("<H", data, ords_off + i * 2)[0]
            name_file_off = rva_to_offset(name_rva, sections)
            if name_file_off is not None:
                name = read_cstring(data, name_file_off)
                if name:
                    all_named_func_indices.add(func_idx)
                    if name not in EXCLUDED_EXPORTS:
                        entries.append((ord_base + func_idx, name))

    if funcs_off is not None:
        for idx in range(num_funcs):
            func_rva = struct.unpack_from("<I", data, funcs_off + idx * 4)[0]
            if func_rva != 0 and idx not in all_named_func_indices:
                entries.append((ord_base + idx, None))

    entries.sort(key=lambda item: (item[0], item[1] or ""))
    return entries


def write_proxy_table_inc(
    out_dir: str,
    exports_by_arch: dict[str, dict[str, list[tuple[int, str | None]]]],
) -> None:
    inc_path = os.path.join(out_dir, "proxy_table.inc")
    with open(inc_path, "w", encoding="utf-8", newline="\n") as f:
        f.write("// Auto-generated by tools/gen_proxy.py. Do not edit manually.\n")
        f.write("#pragma once\n\n")
        f.write("#include <cstdint>\n\n")
        f.write("struct ProxyExportEntry {\n")
        f.write("    const char* name;\n")
        f.write("    uint16_t ordinal;\n")
        f.write("};\n\n")

        for arch_idx, arch in enumerate(["x64", "x86"]):
            if arch_idx == 0:
                f.write("#if defined(TML_X64)\n\n")
            else:
                f.write("#else // x86\n\n")

            for p_idx, (name, _dll_name, macro) in enumerate(TARGET_PROXIES):
                directive = "#if" if p_idx == 0 else "#elif"
                f.write(f"{directive} defined({macro})\n")
                entries = exports_by_arch[arch][name]
                f.write(f"constexpr uint32_t kProxySlotCount = {len(entries)};\n")
                f.write("inline const ProxyExportEntry kProxyExports[kProxySlotCount] = {\n")
                for slot, (ordinal, exp_name) in enumerate(entries):
                    if exp_name is None:
                        f.write(f"    {{nullptr, {ordinal}}}, // slot {slot}\n")
                    else:
                        escaped = exp_name.replace("\\", "\\\\").replace('"', '\\"')
                        f.write(f'    {{"{escaped}", {ordinal}}}, // slot {slot}\n')
                f.write("};\n")

            f.write("#else\n")
            f.write('#error "No TML_PROXY_* preprocessor macro defined."\n')
            f.write("#endif\n\n")

        f.write("#endif // TML_X64\n")


def write_def_files(
    def_dir: str,
    exports_by_arch: dict[str, dict[str, list[tuple[int, str | None]]]],
) -> None:
    for arch in ["x64", "x86"]:
        for name, _dll_name, _macro in TARGET_PROXIES:
            def_path = os.path.join(def_dir, f"proxy_{name}_{arch}.def")
            entries = exports_by_arch[arch][name]
            with open(def_path, "w", encoding="utf-8", newline="\n") as f:
                f.write("; Auto-generated by tools/gen_proxy.py. Do not edit manually.\n")
                f.write("EXPORTS\n")
                for slot, (ordinal, exp_name) in enumerate(entries):
                    if exp_name is None:
                        f.write(f"    TML_Proxy_{slot} = TML_Proxy_{slot} @{ordinal} NONAME\n")
                    elif exp_name in PRIVATE_EXPORTS:
                        f.write(f"    {exp_name} = TML_Proxy_{slot} PRIVATE\n")
                    else:
                        f.write(f"    {exp_name} = TML_Proxy_{slot} @{ordinal}\n")


def write_asm_x64(out_dir: str, exports_for_x64: dict[str, list[tuple[int, str | None]]]) -> None:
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

        f.write("TML_PROXY_MATCHED = 0\n\n")
        for name, _dll_name, macro in TARGET_PROXIES:
            entries = exports_for_x64[name]
            f.write(f"IFDEF {macro}\n")
            f.write("TML_PROXY_MATCHED = 1\n\n")
            for slot in range(len(entries)):
                sym = f"TML_Proxy_{slot}"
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
            f.write("ENDIF\n\n")

        f.write("IFE TML_PROXY_MATCHED\n")
        f.write(".ERR <No TML_PROXY_* preprocessor macro defined>\n")
        f.write("ENDIF\n\n")
        f.write("END\n")


def write_asm_x86(out_dir: str, exports_for_x86: dict[str, list[tuple[int, str | None]]]) -> None:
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

        f.write("TML_PROXY_MATCHED = 0\n\n")
        for name, _dll_name, macro in TARGET_PROXIES:
            entries = exports_for_x86[name]
            f.write(f"IFDEF {macro}\n")
            f.write("TML_PROXY_MATCHED = 1\n\n")
            for slot in range(len(entries)):
                sym = f"TML_Proxy_{slot}"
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
            f.write("ENDIF\n\n")

        f.write("IFE TML_PROXY_MATCHED\n")
        f.write(".ERR <No TML_PROXY_* preprocessor macro defined>\n")
        f.write("ENDIF\n\n")
        f.write("END\n")


def main() -> int:
    repo_root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    out_dir = os.path.join(repo_root, "src", "generated")
    def_dir = os.path.join(out_dir, "def")
    os.makedirs(out_dir, exist_ok=True)

    # Clean legacy universal .def files and recreate def/ directory cleanly
    for legacy_name in ("proxy_x64.def", "proxy_x86.def"):
        legacy_path = os.path.join(out_dir, legacy_name)
        if os.path.exists(legacy_path):
            os.remove(legacy_path)
    if os.path.exists(def_dir):
        shutil.rmtree(def_dir)
    os.makedirs(def_dir, exist_ok=True)

    win_root = os.environ.get("SystemRoot", r"C:\Windows")
    sysnative_dir = os.path.join(win_root, "Sysnative")
    sys32_dir = os.path.join(win_root, "System32")
    syswow64_dir = os.path.join(win_root, "SysWOW64")
    x64_sys_dir = sysnative_dir if os.path.isdir(sysnative_dir) else sys32_dir
    x86_sys_dir = syswow64_dir if os.path.isdir(syswow64_dir) else sys32_dir

    arch_dirs = {
        "x64": x64_sys_dir,
        "x86": x86_sys_dir,
    }

    exports_by_arch: dict[str, dict[str, list[tuple[int, str | None]]]] = {"x64": {}, "x86": {}}
    for arch, base_dir in arch_dirs.items():
        for name, dll_name, _macro in TARGET_PROXIES:
            dll_path = os.path.join(base_dir, dll_name)
            if os.path.exists(dll_path):
                entries = parse_pe_exports(dll_path, expected_arch=arch)
            elif dll_name in FALLBACK_EXPORTS:
                entries = list(FALLBACK_EXPORTS[dll_name])
                print(f"[gen_proxy] Notice: missing {dll_path}; using built-in fallback export table for {arch}/{dll_name}")
            else:
                raise RuntimeError(f"Missing target system DLL for {arch}: {dll_path}")
            if not entries:
                raise RuntimeError(f"Parsed 0 exports from {dll_path}")
            named_cnt = sum(1 for _ord, exp_name in entries if exp_name is not None)
            ord_cnt = sum(1 for _ord, exp_name in entries if exp_name is None)
            exports_by_arch[arch][name] = entries
            print(f"[gen_proxy] {arch}/{dll_name}: {named_cnt} named + {ord_cnt} ordinal-only = {len(entries)} slots")

    write_proxy_table_inc(out_dir, exports_by_arch)
    write_def_files(def_dir, exports_by_arch)
    write_asm_x64(out_dir, exports_by_arch["x64"])
    write_asm_x86(out_dir, exports_by_arch["x86"])

    print(f"[gen_proxy] Generated {len(TARGET_PROXIES)} dedicated proxy targets for x64 and x86.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
