# TxtModLoader AI Modding Guide (Token-Minimal Reference)

Use `TxtModLoader` instead of building a C++ DLL. Drop the prebuilt DLL + `modloader.ini` into the game folder and author `.txt` mod file(s) in `mods\`.

## 1. Deployment & Proxy Setup
1. Check target game bitness (`dumpbin /headers Game.exe | findstr machine`):
   - `x64` -> copy `dist\x64\version.dll`
   - `x86` -> copy `dist\x86\version.dll`
2. Check imported DLLs (`dumpbin /imports Game.exe`): rename the copied DLL to one the game imports:
   - Supported universal proxy names: `version.dll`, `winmm.dll`, `dinput8.dll`, `dxgi.dll`, `xinput1_3.dll`, `xinput1_4.dll`, `xinput9_1_0.dll`, `dsound.dll`, `msimg32.dll` (or `*.asi` for ASI loaders).
3. Copy `dist\modloader.ini` alongside the DLL. For SteamStub/encrypted executables, set `wait_anchor` + `wait_bytes` in `[Mod]` so patching waits until decrypted.
4. Write mods in `<GameDir>\mods\01_<mod>.txt`. User can press `F5` (or set `AutoReloadOnSave=1`) to hot-reload without restarting, and inspect `modloader.log` (or press `F9` for live console).

## 2. Address Expressions
Usable in `target`, `wait_anchor`, and `[Symbol]`:
- `va(0x1407684D0)` — rebased from `[Mod]` `image_base` (defaults: `0x140000000` x64, `0x400000` x86)
- `exe + 0x12340` or `rva(0x12340)` or `"GameDll.dll" + 0x1234`
- `export("kernel32.dll", "CreateFileW")` or `export("exe", "FnName")`
- `@SymbolName` (plus `+ 0x10` / `- 4` offsets on any expression)
- `aob("48 8B 05 ?? ?? ?? ??", module="exe", section=".text", occurrence=1, offset=0, follow_call=false, rip_rel=disp_off)`
  - Half-byte wildcards supported: `4?`, `?A`, `??`.
  - `follow_call=true`: follows `E8`/`E9 rel32` at `match + offset`.
  - `rip_rel=3` (or `rip_disp=3, rip_len=7`): resolves `[rip + disp32]` into target VA.

## 3. Section Reference
All section/key names are case-insensitive. Comments: `;`, `#`, `//`.

### `[Mod]` (optional header per `.txt`)
`name = "..."`, `enabled = true|false`, `exe = "Game.exe"`, `image_base = 0x140000000`, `wait_anchor = ...`, `wait_bytes = "..."`, `wait_timeout_ms = 30000`.

### `[Vars]`
`$VarName = 255` | `2.5` | `0x10` | `"text"` | `true`.

### `[Symbol]`
`@MyFn = aob("...")` or `@GetFol = va(0x1407563F0)`.

### `[Patch]` (Reversible on F5 hot-reload)
`name`, `if = <expr>`, `target = <addr>`, `expected = "hex ??"` (optional safety check), `offset = 0`.
Write one of:
- `bytes = "B0 01 90 90"` | `nop = 6`
- `u8|i8|u16|i16|u32|i32|u64|i64|f32|f64 = <expr>`
- `ascii = "str"` | `utf16 = "str"` (optional `zero_pad = N`)

### `[Codecave]` (alias `[Asm]`)
Runtime two-pass x86/x64 assembler near `target`.
Keys: `name`, `if`, `target`, `offset`, `expected`, `stolen = auto | <N>=5+`, `asm = { ... }`.
- Built-ins inside `asm`: `resume` (`target+stolen`), `trampoline` (relocated stolen + jmp resume), `emit_stolen` (inlines relocated stolen instructions), `@Symbol`, `$Var`, local `label:` / `.lbl:`.
- If `asm` does not end with `jmp` or `ret`, `jmp resume` is appended automatically.
- Supports GPRs (`rax..r15`/`eax..edi`), XMM (`xmm0..xmm15`), `[base+idx*scale+disp]`, `byte/word/dword/qword ptr`, `mov/movzx/movsx/movsxd/lea/add/sub/and/or/xor/cmp/test/imul/idiv/shl/shr/sar/cmovcc/setcc/jcc/jmp/call`, scalar SSE (`movss/movsd/addss/mulss/comiss/cvtsi2ss/...`), and `db/dw/dd/dq/df/align`.

### `[Hook]` (Full-context hook + optional return hook)
Keys: `name`, `if`, `target`, `offset`, `expected`, `call_site = false|true`, `abi = auto|cdecl|stdcall|thiscall|fastcall`, `stack_bytes = 0` (x86 `stdcall`/`thiscall` `return_val` cleanup), `on_enter = { ... }` (alias `code`), `on_leave = { ... }`.
Language inside `{ ... }`:
- Registers: `rax..r15`, `eax..edi`, `xmm0..xmm15`, `arg1..arg8`, `farg1..farg4`, `caller`; in `on_leave`: `ret`, `iret`, `fret`, `dret`, `fpu_ret`, saved `arg1..arg6`, and locals from `on_enter`.
- Typed memory: `u8[addr]`, `i8[...]`, `u16[...]`, `i16[...]`, `u32[...]`, `i32[...]`, `u64[...]`, `i64[...]`, `f32[...]`, `f64[...]`, `ptr[...]`.
- Control flow: `if (c) { ... } else { ... }`, `while (c) { ... }` (capped at 100k iters).
- Actions:
  - `return_val(v)` / `freturn_val(v)` — returns early in `on_enter` without running original function.
  - `skip_original()` / `jump(addr)` — skips stolen bytes or jumps elsewhere.
  - `call(fnAddr, [abi,] a1..a8)` / `fcall(...)` — calls an internal game function.
  - `log("fmt {arg1:x} {ret}", ...)` | `beep([freq, ms])`.
  - Helpers: `min, max, clamp, abs, round, floor, ceil, int, uint, float, is_readable(addr, len), str(addr), wstr(addr), str_eq, str_ieq, str_icontains, str_len, write_str(addr, s, maxBytes), select(cond, a, b), pick(idx, v0, v1, ...), tick_ms(), buf(id, size), alloc(size), memcpy(dst, src, len), memset(dst, byte, len), memcmp(a, b, len), write_hex(dst, "AA BB ...")`.
  - Note: inside `{ ... }` code/widget blocks, use `//` or `#` for comments (never `;`, which separates statements).

### `[Trace]` (Zero-code RE logger)
Keys: `name`, `if`, `target`, `offset`, `call_site`, `abi`, `max_hits = 100`, `throttle_ms = 0`, `condition = <expr>`, `message = "caller={caller:x} arg1={arg1:x}"`, `stack_frames = 0`.

### `[Tick]` (alias `[Freeze]`)
`name`, `if`, `interval_ms = 100`, `code = { ... }`.

### `[Hotkey]`
`name`, `key = "Ctrl+F2"`, `toggle = $VarName`, `beep = true`, `on_press = { ... }`.

### `[FileRedirect]`
- Loose folder: `loose_dir = "{mod_dir}\mods\files"`
- Pattern: `match = "*\SYS-DATA.BIN"`, `to = "{mod_dir}\SaveData\SYS-DATA.BIN"` (or `replace_dir = "..."`).

### `[Window]`
`borderless = true`, `width = 0`, `height = 0`, `pos_x = auto`, `pos_y = auto`, `prevent_topmost = true`.

### `[UI]` (In-Game `F10` Mod Menu — DX11/DX9/OpenGL Overlay + Popup Fallback)
Keys: `tab = "Tab Name"`, `if = <expr>`, `widgets = { ... }`.
User changes to `var=$X` auto-save to `mods\mod_settings.ini`; all `$Vars` also appear in the built-in `Mods & Variables` tab.
Widgets inside `widgets = { ... }`:
- `header("Title")`, `separator()`, `same_line()`, `spacing()`, `begin_group()`, `end_group()`
- `label("Text {expr}")` (live interpolated expressions/memory)
- `checkbox("Label", var=$Var | mem=u8[addr], reload=false)`
- `slider_int("Label", var=$Var | mem=i32[addr], min=0, max=100, fmt="%d")`
- `slider_float("Label", var=$Var | mem=f32[addr], min=0.0, max=10.0, fmt="%.2f")`
- `input_int("Label", var=$Var | mem=u32[addr], min=0, max=9999, step=1, freeze=false)`
- `input_float("Label", var=$Var | mem=f32[addr], min=0.0, max=999.0, step=0.1, freeze=false)`
- `input_text("Label", var=$Var | mem=ascii[addr], max_len=64)`
- `combo("Label", var=$Var | mem=u8[addr], options="0:Off,1:Low,2:High")`
- `button("Label", on_click={ ... }, reload=false)`
- `progress_bar("Label", cur=<expr>, max=<expr>, text="...", color=0xRRGGBB, height=18)`
- Optional named args on widgets: `tooltip="..."`, `if=<expr>`, `same_line=true`, `color=<expr>` (on `label` and `progress_bar`).
- Built-in VM helpers for buttons/hotkeys: `reload_mods()`, `toggle_gui()`.

### `[HUD]` (Always-On Pass-Through Corner Overlay)
Renders even while the `F10` menu is closed without capturing mouse/keyboard input. Multiple `[HUD]` panels in the same corner stack automatically.
- Keys: `name = "..."`, `if = <expr>` (evaluated live per frame!), `corner = <expr>` (`0=TL, 1=TR, 2=BL, 3=BR`), `alpha = 0.82`, `width = 290`, `widgets = { ... }` (supports `header`, `separator`, `same_line`, `spacing`, `begin_group`, `end_group`, `label`, `progress_bar`).
