# libndk_translation 37.2 r08 fixes

Byte patches for two bugs in Google's arm64 translator (`libndk_translation.so` 37.2 r08,
BuildId `2ca17db7f675b311f11c4b13525c6b0e`) and in its `libproxy_arm64_to_x86_64_*.so` libraries.
Together they keep WordCraft (`ai.storyteller.wordcraft.android`, Rust) from crashing at start.
The binaries are proprietary and never go into git: this folder only holds the patcher, its table
and the generator that made the table.

```sh
python3 ndk-translation-fixes/apply_ndk_fixes.py vendor/pc-ndk-local
```

- The patcher only touches files whose sha256 is the original 37.2 r08 one, and skips files that are
  already patched. Any other content stops it before a single byte is written.
- Every patch also checks its old bytes, and the result must have the expected sha256.
- The originals are kept once as `vendor/pc-ndk-local/<library>.orig-37.2r08`, outside `system/`, so the
  build does not install them.
- `gen_fixes.py vendor/pc-ndk-local/system/lib64 > fixes.json` rebuilds the table from the untouched
  binaries. It needs `objdump` and `readelf`.

## Fix 1: narrow JNI and proxy returns (`narrow-return`)

The trampolines that call a host function for the guest store its result into the guest's `x0` slot
with a 1- or 2-byte store (`mov %al,(%rbx)` / `mov %ax,(%rbx)`). Bits 8..63 or 16..63 keep what `x0`
held before the call: the `JNIEnv*` the guest passed in. arm64 code that reads all of `w0` then sees
garbage. The Rust `jni` crate tests `cbz w0` after `ExceptionCheck`, sees a pending exception that does
not exist and panics with `Expected an exception after ExceptionCheck` (jni 0.22.4 `env.rs:706`).

Fixed sites:

- **`libndk_translation.so`, 48 sites:** `IsAssignableFrom`, `IsSameObject`, `IsInstanceOf`,
  `ExceptionCheck`, `Get{,Static}{Boolean,Byte,Char,Short}Field` and the A trampolines of
  `Call{,Nonvirtual,Static}{Boolean,Byte,Char,Short}Method`. The plain and V trampolines also go through
  the A trampolines.
- **13 proxy libraries, 54 sites:** every proxy function that returns `bool`, `GLboolean`, `uint16_t`
  (`AFont_getWeight`) or `GLshort` (`glGetStageIndexNV`).

The fix extends the value to 64 bits, as Berberis does in `guest_abi/arm64/.../guest_params_arch.h`:

- zero-extension for `jboolean`, `jchar`, `bool`, `GLboolean` and `uint16_t`;
- sign-extension for `jbyte`, `jshort` and `GLshort`.

The store becomes a jump into the `int3` padding between functions. A cave there extends the value,
writes all of `x0` and jumps back. No instruction moves, so the host call still returns into the
original function:

- **61 sites:** a 2-byte `jmp rel8` reaches a cave nearby. When no padding gap is big enough, the cave
  is split into two pieces chained by `jmp rel8`.
- **41 sites:** no padding is in `rel8` reach. A `jmp rel32` detour also carries the next instructions
  (5 bytes or more). The generator refuses to move an instruction that is a branch target, is
  `%rip`-relative, or is a relative branch or call.

A trampoline that stores 32 bits (`jint`) is not changed: arm64 code reads those results through `w0`.

## Fix 2: 32-bit logical shift right of two constants (`shrl-fold`)

The heavy optimizer's instruction folding (`x86_64::InsnFolding::NewInsnFromTwoImmediatesOperation`,
open source in `frameworks/libs/binary_translation/cpu_emulation/backend/x86_64/insn_folding.cc`)
folds a `SHRL` whose two operands are constants as `static_cast<uint32_t>(imm1 >> (imm2 % 32))`, with
`imm1` being 64 bits. The source must be truncated before the shift:
`static_cast<uint32_t>(imm1) >> (imm2 % 32)`.

Effects on arm64 code:

- `mov x9, #0xffffffff00000000; lsr w0, w9, #5` gives `0xf8000000` instead of `0`;
- `mov x9, #-1; lsr w0, w9, #5` gives `0xffffffff` instead of `0x7ffffff`;
- `ubfx w` has the same bug;
- vello_common 0.2.0 (`strip.rs:441`) indexes with `0xf8000000` and panics with `index out of bounds`.

Only code that reaches the heavy optimizer is affected: all of it in `berberis.mode=heavy-optimize`,
and hot code in `two-gear`. The interpreter and the lite translator are correct, and so are
`ro.berberis.flags=disable-heavy-opts` and a source value that comes from memory.

The patch is one instruction at `0x45945f`: `shr %cl,%rdx` (`48 d3 ea`) becomes `shr %cl,%edx; nop`
(`d3 ea 90`). The 32-bit shift uses the low half of the constant and clears the high half. The `Shll`
case, which jumps past this instruction, does not change.

## Every patch

### `libndk_translation.so`

In: `0bc127323f8b3937deb03b9208c9d0c6434aa934e2fa4f6325b61256a8d8bc24`  
Out: `2e5dfe7f2fe59a48523a92cfbb66c7ca17ed00e95d6cc5fcd090e45e2f7dbe90`

| Offset | Old bytes | New bytes | What |
|---|---|---|---|
| `0x3b3b91` | `cccccccccccccccccccccccccccccc` | `0fb6c0488903488b75c8e940090000` | cave for CallBooleanMethodA (z8) store at 0x3b44da |
| `0x3b3cdc` | `8803` | `eb54` | IsAssignableFrom (z8) store at 0x3b3cdc |
| `0x3b3d32` | `cccccccccccccccc` | `0fb6c0488903eba4` | cave for IsAssignableFrom (z8) store at 0x3b3cdc |
| `0x3b3f0a` | `cccccccccc` | `488903eb62` | cave for IsSameObject (z8) store at 0x3b3f6f |
| `0x3b3f3a` | `cccccccccc` | `0fb6c0ebcb` | cave for IsSameObject (z8) store at 0x3b3f6f |
| `0x3b3f6f` | `8803` | `ebc9` | IsSameObject (z8) store at 0x3b3f6f |
| `0x3b41c4` | `cccccccccccccccc` | `488903e9370b0000` | cave for CallByteMethodA (s8) store at 0x3b4748 |
| `0x3b422f` | `8803` | `eb53` | IsInstanceOf (z8) store at 0x3b422f |
| `0x3b4284` | `cccccccccccccccc` | `0fb6c0488903eba5` | cave for IsInstanceOf (z8) store at 0x3b422f |
| `0x3b4444` | `cccccccccccccccc` | `488903e938050000` | cave for CallByteMethodA (s8) store at 0x3b469a |
| `0x3b44da` | `8803488b75c8` | `e9b2f6ffff90` | CallBooleanMethodA (z8) store at 0x3b44da |
| `0x3b4588` | `8803488b75c8` | `e9b40e000090` | CallBooleanMethodA (z8) store at 0x3b4588 |
| `0x3b45f8` | `8803` | `eb09` | CallBooleanMethodA (z8) store at 0x3b45f8 |
| `0x3b4603` | `cccccccccccccccc` | `0fb6c0488903ebef` | cave for CallBooleanMethodA (z8) store at 0x3b45f8 |
| `0x3b469a` | `8803488b75c8` | `e92401000090` | CallByteMethodA (s8) store at 0x3b469a |
| `0x3b4748` | `8803488b75c8` | `e9f703000090` | CallByteMethodA (s8) store at 0x3b4748 |
| `0x3b47b8` | `88035b415c` | `e9c4220000` | CallByteMethodA (s8) store at 0x3b47b8 |
| `0x3b47c3` | `cccccccccccccccccc` | `480fbec0e978fcffff` | cave for CallByteMethodA (s8) store at 0x3b469a |
| `0x3b485a` | `668903488b75c8` | `e9b22300009090` | CallCharMethodA (z16) store at 0x3b485a |
| `0x3b4908` | `668903488b75c8` | `e9542300009090` | CallCharMethodA (z16) store at 0x3b4908 |
| `0x3b4978` | `6689035b415c` | `e9d506000090` | CallCharMethodA (z16) store at 0x3b4978 |
| `0x3b4984` | `cccccccccccccccccc` | `488b75c8e913fdffff` | cave for CallByteMethodA (s8) store at 0x3b469a |
| `0x3b4a1a` | `668903488b75c8` | `e9a50400009090` | CallShortMethodA (s16) store at 0x3b4a1a |
| `0x3b4ac8` | `668903488b75c8` | `e9650700009090` | CallShortMethodA (s16) store at 0x3b4ac8 |
| `0x3b4b38` | `6689035b415c` | `e9e433000090` | CallShortMethodA (s16) store at 0x3b4b38 |
| `0x3b4b44` | `cccccccccccccccccc` | `480fbec0e977f6ffff` | cave for CallByteMethodA (s8) store at 0x3b4748 |
| `0x3b4d03` | `cccccccccccccccccc` | `488b75c8e942faffff` | cave for CallByteMethodA (s8) store at 0x3b4748 |
| `0x3b4ec4` | `cccccccccccccccccc` | `480fbfc0e9c7000000` | cave for CallShortMethodA (s16) store at 0x3b4a1a |
| `0x3b4f94` | `cccccccccccccccc` | `488903e9d8010000` | cave for CallShortMethodA (s16) store at 0x3b4a1a |
| `0x3b5052` | `cccccccccccccccccccccccccccc` | `0fb7c04889035b415ce91ef9ffff` | cave for CallCharMethodA (z16) store at 0x3b4978 |
| `0x3b5174` | `cccccccccccccccccc` | `488b75c8e9a4f8ffff` | cave for CallShortMethodA (s16) store at 0x3b4a1a |
| `0x3b5232` | `cccccccccccccccccc` | `480fbfc0e90d010000` | cave for CallShortMethodA (s16) store at 0x3b4ac8 |
| `0x3b5348` | `cccccccccccccccc` | `488903e9a2000000` | cave for CallShortMethodA (s16) store at 0x3b4ac8 |
| `0x3b53f2` | `cccccccccccccccccc` | `488b75c8e9d4f6ffff` | cave for CallShortMethodA (s16) store at 0x3b4ac8 |
| `0x3b5441` | `cccccccccccccccccccccccccccccc` | `0fb6c0488903488b75c8e93ef1ffff` | cave for CallBooleanMethodA (z8) store at 0x3b4588 |
| `0x3b55d8` | `cccccccccccccccc` | `488903e9f4110000` | cave for CallNonvirtualShortMethodA (s16) store at 0x3b5d63 |
| `0x3b5634` | `cccccccccccccccccc` | `488b75c8e98f020000` | cave for CallNonvirtualByteMethodA (s8) store at 0x3b58c6 |
| `0x3b56d6` | `8803488b75c8` | `e9462b000090` | CallNonvirtualBooleanMethodA (z8) store at 0x3b56d6 |
| `0x3b5793` | `8803` | `eb32` | CallNonvirtualBooleanMethodA (z8) store at 0x3b5793 |
| `0x3b57c7` | `cccccccccccccccc` | `0fb6c0488903ebc6` | cave for CallNonvirtualBooleanMethodA (z8) store at 0x3b5793 |
| `0x3b5812` | `8803` | `eb0f` | CallNonvirtualBooleanMethodA (z8) store at 0x3b5812 |
| `0x3b5823` | `cccccccccccccccc` | `0fb6c0488903ebe9` | cave for CallNonvirtualBooleanMethodA (z8) store at 0x3b5812 |
| `0x3b58c6` | `8803488b75c8` | `e9ec00000090` | CallNonvirtualByteMethodA (s8) store at 0x3b58c6 |
| `0x3b5983` | `8803488b75c8` | `e97c02000090` | CallNonvirtualByteMethodA (s8) store at 0x3b5983 |
| `0x3b59b7` | `cccccccccccccccccc` | `480fbec0e953000000` | cave for CallNonvirtualByteMethodA (s8) store at 0x3b58c6 |
| `0x3b5a02` | `88034883c408` | `e98005000090` | CallNonvirtualByteMethodA (s8) store at 0x3b5a02 |
| `0x3b5a13` | `cccccccccccccccc` | `488903e919fcffff` | cave for CallNonvirtualByteMethodA (s8) store at 0x3b58c6 |
| `0x3b5ab6` | `668903488b75c8` | `e9f62800009090` | CallNonvirtualCharMethodA (z16) store at 0x3b5ab6 |
| `0x3b5b73` | `668903488b75c8` | `e9892800009090` | CallNonvirtualCharMethodA (z16) store at 0x3b5b73 |
| `0x3b5ba8` | `cccccccccccccccc` | `488903e944020000` | cave for CallNonvirtualByteMethodA (s8) store at 0x3b5983 |
| `0x3b5bf2` | `6689034883c408` | `e96a2b00009090` | CallNonvirtualCharMethodA (z16) store at 0x3b5bf2 |
| `0x3b5c04` | `cccccccccccccccccc` | `480fbec0e99bffffff` | cave for CallNonvirtualByteMethodA (s8) store at 0x3b5983 |
| `0x3b5ca6` | `668903488b75c8` | `e9290500009090` | CallNonvirtualShortMethodA (s16) store at 0x3b5ca6 |
| `0x3b5d63` | `668903488b75c8` | `e91f0a00009090` | CallNonvirtualShortMethodA (s16) store at 0x3b5d63 |
| `0x3b5d98` | `cccccccccccccccc` | `488903e943020000` | cave for CallNonvirtualByteMethodA (s8) store at 0x3b5a02 |
| `0x3b5de2` | `6689034883c408` | `e9fb0b00009090` | CallNonvirtualShortMethodA (s16) store at 0x3b5de2 |
| `0x3b5df4` | `cccccccccccccccccc` | `488b75c8e98cfbffff` | cave for CallNonvirtualByteMethodA (s8) store at 0x3b5983 |
| `0x3b5f87` | `cccccccccccccccccc` | `480fbec0e908feffff` | cave for CallNonvirtualByteMethodA (s8) store at 0x3b5a02 |
| `0x3b5fe3` | `cccccccccccccccccc` | `4883c408e91cfaffff` | cave for CallNonvirtualByteMethodA (s8) store at 0x3b5a02 |
| `0x3b6178` | `cccccccccccccccc` | `488903e903050000` | cave for CallNonvirtualShortMethodA (s16) store at 0x3b5ca6 |
| `0x3b61d4` | `cccccccccccccccccc` | `480fbfc0e99bffffff` | cave for CallNonvirtualShortMethodA (s16) store at 0x3b5ca6 |
| `0x3b6683` | `cccccccccccccccccc` | `488b75c8e921f6ffff` | cave for CallNonvirtualShortMethodA (s16) store at 0x3b5ca6 |
| `0x3b6787` | `cccccccccccccccccc` | `480fbfc0e948eeffff` | cave for CallNonvirtualShortMethodA (s16) store at 0x3b5d63 |
| `0x3b67d4` | `cccccccccccccccccc` | `488b75c8e98df5ffff` | cave for CallNonvirtualShortMethodA (s16) store at 0x3b5d63 |
| `0x3b684f` | `88034883c408` | `e9dd22000090` | GetBooleanField (z8) store at 0x3b684f |
| `0x3b688f` | `88034883c408` | `e98e02000090` | GetByteField (s8) store at 0x3b688f |
| `0x3b68cf` | `6689034883c408` | `e9ad2200009090` | GetCharField (z16) store at 0x3b68cf |
| `0x3b690f` | `6689034883c408` | `e9400400009090` | GetShortField (s16) store at 0x3b690f |
| `0x3b69e2` | `cccccccccccccccccc` | `480fbfc0e947000000` | cave for CallNonvirtualShortMethodA (s16) store at 0x3b5de2 |
| `0x3b6a32` | `cccccccccccccccc` | `488903e998000000` | cave for CallNonvirtualShortMethodA (s16) store at 0x3b5de2 |
| `0x3b6a81` | `cccccccccccccccccccccccccccccc` | `480fbec04889035b415ce92dddffff` | cave for CallByteMethodA (s8) store at 0x3b47b8 |
| `0x3b6ad2` | `cccccccccccccccccc` | `4883c408e90ef3ffff` | cave for CallNonvirtualShortMethodA (s16) store at 0x3b5de2 |
| `0x3b6b22` | `cccccccccccccccccc` | `480fbec0e947000000` | cave for GetByteField (s8) store at 0x3b688f |
| `0x3b6b72` | `cccccccccccccccc` | `488903e948000000` | cave for GetByteField (s8) store at 0x3b688f |
| `0x3b6bc2` | `cccccccccccccccccc` | `4883c408e9cafcffff` | cave for GetByteField (s8) store at 0x3b688f |
| `0x3b6c11` | `cccccccccccccccccccccccccccccc` | `0fb7c0488903488b75c8e941dcffff` | cave for CallCharMethodA (z16) store at 0x3b485a |
| `0x3b6c61` | `cccccccccccccccccccccccccccccc` | `0fb7c0488903488b75c8e99fdcffff` | cave for CallCharMethodA (z16) store at 0x3b4908 |
| `0x3b6d54` | `cccccccccccccccccc` | `480fbfc0e9b7010000` | cave for GetShortField (s16) store at 0x3b690f |
| `0x3b6f14` | `cccccccccccccccc` | `488903e9b7010000` | cave for GetShortField (s16) store at 0x3b690f |
| `0x3b6faa` | `8803488b75c8` | `e9221c000090` | CallStaticBooleanMethodA (z8) store at 0x3b6faa |
| `0x3b7058` | `8803488b75c8` | `e9c41b000090` | CallStaticBooleanMethodA (z8) store at 0x3b7058 |
| `0x3b70c8` | `88035b415c` | `e9550a0000` | CallStaticBooleanMethodA (z8) store at 0x3b70c8 |
| `0x3b70d3` | `cccccccccccccccccc` | `4883c408e93af8ffff` | cave for GetShortField (s16) store at 0x3b690f |
| `0x3b716a` | `8803488b75c8` | `e92401000090` | CallStaticByteMethodA (s8) store at 0x3b716a |
| `0x3b7218` | `8803488b75c8` | `e9b605000090` | CallStaticByteMethodA (s8) store at 0x3b7218 |
| `0x3b7288` | `88035b415c` | `e9e4190000` | CallStaticByteMethodA (s8) store at 0x3b7288 |
| `0x3b7293` | `cccccccccccccccccc` | `480fbec0e9b8010000` | cave for CallStaticByteMethodA (s8) store at 0x3b716a |
| `0x3b732a` | `668903488b75c8` | `e9921900009090` | CallStaticCharMethodA (z16) store at 0x3b732a |
| `0x3b73d8` | `668903488b75c8` | `e9341900009090` | CallStaticCharMethodA (z16) store at 0x3b73d8 |
| `0x3b7448` | `6689035b415c` | `e9b508000090` | CallStaticCharMethodA (z16) store at 0x3b7448 |
| `0x3b7454` | `cccccccccccccccc` | `488903e9b8010000` | cave for CallStaticByteMethodA (s8) store at 0x3b716a |
| `0x3b74ea` | `668903488b75c8` | `e9550700009090` | CallStaticShortMethodA (s16) store at 0x3b74ea |
| `0x3b7598` | `668903488b75c8` | `e9d70900009090` | CallStaticShortMethodA (s16) store at 0x3b7598 |
| `0x3b7608` | `6689035b415c` | `e95417000090` | CallStaticShortMethodA (s16) store at 0x3b7608 |
| `0x3b7614` | `cccccccccccccccccc` | `488b75c8e953fbffff` | cave for CallStaticByteMethodA (s8) store at 0x3b716a |
| `0x3b77d3` | `cccccccccccccccccc` | `480fbec0e9b8010000` | cave for CallStaticByteMethodA (s8) store at 0x3b7218 |
| `0x3b7994` | `cccccccccccccccc` | `488903e9c8000000` | cave for CallStaticByteMethodA (s8) store at 0x3b7218 |
| `0x3b7a64` | `cccccccccccccccccc` | `488b75c8e9b1f7ffff` | cave for CallStaticByteMethodA (s8) store at 0x3b7218 |
| `0x3b7b22` | `cccccccccccccccccccccccccccc` | `0fb6c04889035b415ce99df5ffff` | cave for CallStaticBooleanMethodA (z8) store at 0x3b70c8 |
| `0x3b7c44` | `cccccccccccccccccc` | `480fbfc0e9cb010000` | cave for CallStaticShortMethodA (s16) store at 0x3b74ea |
| `0x3b7d02` | `cccccccccccccccccccccccccccc` | `0fb7c04889035b415ce93ef7ffff` | cave for CallStaticCharMethodA (z16) store at 0x3b7448 |
| `0x3b7e18` | `cccccccccccccccc` | `488903e9b3000000` | cave for CallStaticShortMethodA (s16) store at 0x3b74ea |
| `0x3b7ed3` | `cccccccccccccccccc` | `488b75c8e915f6ffff` | cave for CallStaticShortMethodA (s16) store at 0x3b74ea |
| `0x3b7f21` | `cccccccccccccccccccccccccccccc` | `480fbfc04889035b415ce90eccffff` | cave for CallShortMethodA (s16) store at 0x3b4b38 |
| `0x3b7f74` | `cccccccccccccccccc` | `480fbfc0e905020000` | cave for CallStaticShortMethodA (s16) store at 0x3b7598 |
| `0x3b7fef` | `88034883c408` | `e9ed14000090` | GetStaticBooleanField (z8) store at 0x3b7fef |
| `0x3b802f` | `88034883c408` | `e93e02000090` | GetStaticByteField (s8) store at 0x3b802f |
| `0x3b806f` | `6689034883c408` | `e9dd5700009090` | GetStaticCharField (z16) store at 0x3b806f |
| `0x3b80af` | `6689034883c408` | `e9ae0200009090` | GetStaticShortField (s16) store at 0x3b80af |
| `0x3b8182` | `cccccccccccccccc` | `488903e948000000` | cave for CallStaticShortMethodA (s16) store at 0x3b7598 |
| `0x3b81d2` | `cccccccccccccccccc` | `488b75c8e9c4f3ffff` | cave for CallStaticShortMethodA (s16) store at 0x3b7598 |
| `0x3b8221` | `cccccccccccccccccccccccccccccc` | `0fb6c0488903488b75c8e9acd4ffff` | cave for CallNonvirtualBooleanMethodA (z8) store at 0x3b56d6 |
| `0x3b8272` | `cccccccccccccccccc` | `480fbec0e947000000` | cave for GetStaticByteField (s8) store at 0x3b802f |
| `0x3b82c2` | `cccccccccccccccc` | `488903e948000000` | cave for GetStaticByteField (s8) store at 0x3b802f |
| `0x3b8312` | `cccccccccccccccccc` | `4883c408e91afdffff` | cave for GetStaticByteField (s8) store at 0x3b802f |
| `0x3b8362` | `cccccccccccccccccc` | `480fbfc0e969030000` | cave for GetStaticShortField (s16) store at 0x3b80af |
| `0x3b83b1` | `cccccccccccccccccccccccccccccc` | `0fb7c0488903488b75c8e9fdd6ffff` | cave for CallNonvirtualCharMethodA (z16) store at 0x3b5ab6 |
| `0x3b8401` | `cccccccccccccccccccccccccccccc` | `0fb7c0488903488b75c8e96ad7ffff` | cave for CallNonvirtualCharMethodA (z16) store at 0x3b5b73 |
| `0x3b86d4` | `cccccccccccccccc` | `488903e9db060000` | cave for GetStaticShortField (s16) store at 0x3b80af |
| `0x3b8761` | `cccccccccccccccccccccccccccccc` | `0fb7c04889034883c408e989d4ffff` | cave for CallNonvirtualCharMethodA (z16) store at 0x3b5bf2 |
| `0x3b8b31` | `cccccccccccccccccccccccccccccc` | `0fb6c04889034883c408e915ddffff` | cave for GetBooleanField (z8) store at 0x3b684f |
| `0x3b8b81` | `cccccccccccccccccccccccccccccc` | `0fb7c04889034883c408e946ddffff` | cave for GetCharField (z16) store at 0x3b68cf |
| `0x3b8bd1` | `cccccccccccccccccccccccccccccc` | `0fb6c0488903488b75c8e9d0e3ffff` | cave for CallStaticBooleanMethodA (z8) store at 0x3b6faa |
| `0x3b8c21` | `cccccccccccccccccccccccccccccc` | `0fb6c0488903488b75c8e92ee4ffff` | cave for CallStaticBooleanMethodA (z8) store at 0x3b7058 |
| `0x3b8c71` | `cccccccccccccccccccccccccccccc` | `480fbec04889035b415ce90de6ffff` | cave for CallStaticByteMethodA (s8) store at 0x3b7288 |
| `0x3b8cc1` | `cccccccccccccccccccccccccccccc` | `0fb7c0488903488b75c8e961e6ffff` | cave for CallStaticCharMethodA (z16) store at 0x3b732a |
| `0x3b8d11` | `cccccccccccccccccccccccccccccc` | `0fb7c0488903488b75c8e9bfe6ffff` | cave for CallStaticCharMethodA (z16) store at 0x3b73d8 |
| `0x3b8d61` | `cccccccccccccccccccccccccccccc` | `480fbfc04889035b415ce99ee8ffff` | cave for CallStaticShortMethodA (s16) store at 0x3b7608 |
| `0x3b8db7` | `cccccccccccccccccc` | `4883c408e9f6f2ffff` | cave for GetStaticShortField (s16) store at 0x3b80af |
| `0x3b94e1` | `cccccccccccccccccccccccccccccc` | `0fb6c04889034883c408e905ebffff` | cave for GetStaticBooleanField (z8) store at 0x3b7fef |
| `0x3b95dd` | `8803` | `eb07` | ExceptionCheck (z8) store at 0x3b95dd |
| `0x3b95e6` | `cccccccccccccccc` | `0fb6c0488903ebf1` | cave for ExceptionCheck (z8) store at 0x3b95dd |
| `0x3bd851` | `cccccccccccccccccccccccccccccc` | `0fb7c04889034883c408e916a8ffff` | cave for GetStaticCharField (z16) store at 0x3b806f |
| `0x45945f` | `48d3ea` | `d3ea90` | InsnFolding::NewInsnFromTwoImmediatesOperation, case Shrl: shr %cl,%rdx -> shr %cl,%edx |

### `libproxy_arm64_to_x86_64_libEGL.so`

In: `744b5749004f4725fa50e1332ab971d6965d4ec682f79c811251cb83006754bd`  
Out: `500c70fdc64ba6936ea975b7fd0182a20558ba4f0ee526171f96da04fcba76b6`

| Offset | Old bytes | New bytes | What |
|---|---|---|---|
| `0x3c3a9` | `8803` | `eb07` | _ZNK7android13egl_display_t13haveExtensionEPKcm (z8) store at 0x3c3a9 |
| `0x3c3b2` | `cccccccccccccccc` | `0fb6c0488903ebf1` | cave for _ZNK7android13egl_display_t13haveExtensionEPKcm (z8) store at 0x3c3a9 |
| `0x3e387` | `8803` | `eb39` | glAcquireKeyedMutexWin32EXT (z8) store at 0x3e387 |
| `0x3e3c2` | `cccccccccccccccc` | `0fb6c0488903ebbf` | cave for glAcquireKeyedMutexWin32EXT (z8) store at 0x3e387 |
| `0x3e738` | `8803` | `eb07` | glAreProgramsResidentNV (z8) store at 0x3e738 |
| `0x3e741` | `cccccccccccccccc` | `0fb6c0488903ebf1` | cave for glAreProgramsResidentNV (z8) store at 0x3e738 |
| `0x44bda` | `cccccccccc` | `488903eb13` | cave for glExtIsProgramBinaryQCOM (z8) store at 0x44bf0 |
| `0x44bf0` | `8803` | `eb07` | glExtIsProgramBinaryQCOM (z8) store at 0x44bf0 |
| `0x44bf9` | `cccccccccc` | `0fb6c0ebdc` | cave for glExtIsProgramBinaryQCOM (z8) store at 0x44bf0 |
| `0x491da` | `cccccccccc` | `488903eb14` | cave for glGetStageIndexNV (s16) store at 0x491f0 |
| `0x491f0` | `668903` | `eb0890` | glGetStageIndexNV (s16) store at 0x491f0 |
| `0x491fa` | `cccccccccccc` | `480fbfc0ebda` | cave for glGetStageIndexNV (s16) store at 0x491f0 |
| `0x4b34a` | `cccccccccc` | `0fb6c0eb3b` | cave for glIsEnabledIndexedEXT (z8) store at 0x4b363 |
| `0x4b363` | `8803` | `ebe5` | glIsEnabledIndexedEXT (z8) store at 0x4b363 |
| `0x4b38a` | `cccccccccc` | `488903ebd6` | cave for glIsEnabledIndexedEXT (z8) store at 0x4b363 |
| `0x4b4aa` | `cccccccccc` | `488903eb14` | cave for glIsImageHandleResidentARB (z8) store at 0x4b4c1 |
| `0x4b4c1` | `8803` | `eb07` | glIsImageHandleResidentARB (z8) store at 0x4b4c1 |
| `0x4b4ca` | `cccccccccc` | `0fb6c0ebdb` | cave for glIsImageHandleResidentARB (z8) store at 0x4b4c1 |
| `0x4b58a` | `cccccccccc` | `0fb6c0eb3b` | cave for glIsNamedStringARB (z8) store at 0x4b5a4 |
| `0x4b5a4` | `8803` | `ebe4` | glIsNamedStringARB (z8) store at 0x4b5a4 |
| `0x4b5ca` | `cccccccccc` | `488903ebd7` | cave for glIsNamedStringARB (z8) store at 0x4b5a4 |
| `0x4b62a` | `cccccccccc` | `488903eb26` | cave for glIsPointInFillPathNV (z8) store at 0x4b653 |
| `0x4b653` | `8803` | `eb25` | glIsPointInFillPathNV (z8) store at 0x4b653 |
| `0x4b67a` | `cccccccccc` | `0fb6c0ebab` | cave for glIsPointInFillPathNV (z8) store at 0x4b653 |
| `0x4b6a0` | `8803` | `eb07` | glIsPointInStrokePathNV (z8) store at 0x4b6a0 |
| `0x4b6a9` | `cccccccccc` | `0fb6c0eb1c` | cave for glIsPointInStrokePathNV (z8) store at 0x4b6a0 |
| `0x4b6ca` | `cccccccccc` | `488903ebd3` | cave for glIsPointInStrokePathNV (z8) store at 0x4b6a0 |
| `0x4b8aa` | `cccccccccc` | `488903eb14` | cave for glIsSync (z8) store at 0x4b8c1 |
| `0x4b8c1` | `8803` | `eb07` | glIsSync (z8) store at 0x4b8c1 |
| `0x4b8ca` | `cccccccccc` | `0fb6c0ebdb` | cave for glIsSync (z8) store at 0x4b8c1 |
| `0x4ffd2` | `8803` | `eb07` | glPointAlongPathNV (z8) store at 0x4ffd2 |
| `0x4ffdb` | `cccccccccc` | `0fb6c0eb1a` | cave for glPointAlongPathNV (z8) store at 0x4ffd2 |
| `0x4fffa` | `cccccccccc` | `488903ebd5` | cave for glPointAlongPathNV (z8) store at 0x4ffd2 |
| `0x529da` | `cccccccccc` | `0fb6c0eb3b` | cave for glReleaseKeyedMutexWin32EXT (z8) store at 0x529f4 |
| `0x529f4` | `8803` | `ebe4` | glReleaseKeyedMutexWin32EXT (z8) store at 0x529f4 |
| `0x52a1a` | `cccccccccc` | `488903ebd7` | cave for glReleaseKeyedMutexWin32EXT (z8) store at 0x529f4 |
| `0x57dc1` | `8803` | `eb72` | glVDPAUIsSurfaceNV (z8) store at 0x57dc1 |
| `0x57e35` | `cccccccccccccccc` | `0fb6c0488903eb86` | cave for glVDPAUIsSurfaceNV (z8) store at 0x57dc1 |

### `libproxy_arm64_to_x86_64_libGLESv1_CM.so`

In: `a28997a4083e1b2536b3f0abc2bd4c271b46cbcb996cf2e5abe300e458cd128f`  
Out: `9f459ba480b8717d170696b9b0ea77eea67f6f199e937130bbab1cd38e87f72d`

| Offset | Old bytes | New bytes | What |
|---|---|---|---|
| `0x4518` | `cccccccccccccccc` | `0fb6c0488903eb12` | cave for glExtIsProgramBinaryQCOM (z8) store at 0x4530 |
| `0x4530` | `8803` | `ebe6` | glExtIsProgramBinaryQCOM (z8) store at 0x4530 |

### `libproxy_arm64_to_x86_64_libGLESv2.so`

In: `031f69d94916e37e8d1cd8a8e31f20ed09c5687eed019bc6c372e0a8e145ed2b`  
Out: `ecd58efb0d07d65f2217c4e196bd86d641468072fe4cc13b741364714eb0b282`

| Offset | Old bytes | New bytes | What |
|---|---|---|---|
| `0x8b88` | `cccccccccccccccc` | `0fb6c0488903eb12` | cave for glExtIsProgramBinaryQCOM (z8) store at 0x8ba0 |
| `0x8ba0` | `8803` | `ebe6` | glExtIsProgramBinaryQCOM (z8) store at 0x8ba0 |
| `0x92d7` | `cccccccccccccccc` | `0fb6c0488903eb74` | cave for glIsImageHandleResidentNV (z8) store at 0x9351 |
| `0x9311` | `cccccccccccccccc` | `0fb6c0488903eb1c` | cave for glIsEnabledi (z8) store at 0x9333 |
| `0x9333` | `8803` | `ebdc` | glIsEnabledi (z8) store at 0x9333 |
| `0x9351` | `8803` | `eb84` | glIsImageHandleResidentNV (z8) store at 0x9351 |
| `0x9383` | `8803` | `eb63` | glIsPointInFillPathNV (z8) store at 0x9383 |
| `0x93b0` | `8803` | `eb73` | glIsPointInStrokePathNV (z8) store at 0x93b0 |
| `0x93b9` | `cccccccccc` | `488903eb15` | cave for glIsSync (z8) store at 0x93d1 |
| `0x93d1` | `8803` | `eb07` | glIsSync (z8) store at 0x93d1 |
| `0x93da` | `cccccccccc` | `0fb6c0ebda` | cave for glIsSync (z8) store at 0x93d1 |
| `0x93e8` | `cccccccccccccccc` | `0fb6c0488903eb95` | cave for glIsPointInFillPathNV (z8) store at 0x9383 |
| `0x9425` | `cccccccccccccccc` | `0fb6c0488903eb85` | cave for glIsPointInStrokePathNV (z8) store at 0x93b0 |
| `0x9798` | `cccccccccccccccc` | `0fb6c0488903eb34` | cave for glPointAlongPathNV (z8) store at 0x97d2 |
| `0x97d2` | `8803` | `ebc4` | glPointAlongPathNV (z8) store at 0x97d2 |

### `libproxy_arm64_to_x86_64_libGLESv3.so`

In: `bb0c3ac00f634cc09a769d0e5cb04d9cec7e70e1de3f001ff638f9b3e3627621`  
Out: `d171c37b7575436e50f4ccda070d1dc65a410687c3f17b3c07b5bae7a02425e1`

| Offset | Old bytes | New bytes | What |
|---|---|---|---|
| `0x8b88` | `cccccccccccccccc` | `0fb6c0488903eb12` | cave for glExtIsProgramBinaryQCOM (z8) store at 0x8ba0 |
| `0x8ba0` | `8803` | `ebe6` | glExtIsProgramBinaryQCOM (z8) store at 0x8ba0 |
| `0x92d7` | `cccccccccccccccc` | `0fb6c0488903eb74` | cave for glIsImageHandleResidentNV (z8) store at 0x9351 |
| `0x9311` | `cccccccccccccccc` | `0fb6c0488903eb1c` | cave for glIsEnabledi (z8) store at 0x9333 |
| `0x9333` | `8803` | `ebdc` | glIsEnabledi (z8) store at 0x9333 |
| `0x9351` | `8803` | `eb84` | glIsImageHandleResidentNV (z8) store at 0x9351 |
| `0x9383` | `8803` | `eb63` | glIsPointInFillPathNV (z8) store at 0x9383 |
| `0x93b0` | `8803` | `eb73` | glIsPointInStrokePathNV (z8) store at 0x93b0 |
| `0x93b9` | `cccccccccc` | `488903eb15` | cave for glIsSync (z8) store at 0x93d1 |
| `0x93d1` | `8803` | `eb07` | glIsSync (z8) store at 0x93d1 |
| `0x93da` | `cccccccccc` | `0fb6c0ebda` | cave for glIsSync (z8) store at 0x93d1 |
| `0x93e8` | `cccccccccccccccc` | `0fb6c0488903eb95` | cave for glIsPointInFillPathNV (z8) store at 0x9383 |
| `0x9425` | `cccccccccccccccc` | `0fb6c0488903eb85` | cave for glIsPointInStrokePathNV (z8) store at 0x93b0 |
| `0x9798` | `cccccccccccccccc` | `0fb6c0488903eb34` | cave for glPointAlongPathNV (z8) store at 0x97d2 |
| `0x97d2` | `8803` | `ebc4` | glPointAlongPathNV (z8) store at 0x97d2 |

### `libproxy_arm64_to_x86_64_libaaudio.so`

In: `98fd0f40cdd0439de60e4d122c1d0d2427a9d935a9991568b8bcf7f7d41ad927`  
Out: `4a2d4840aefdd12e2cdf21ca826127754a6433a278c7da1dd7016a392f17d62b`

| Offset | Old bytes | New bytes | What |
|---|---|---|---|
| `0x4395` | `cccccccccccccccc` | `0fb6c0488903eb16` | cave for AAudioStream_isContentSpatialized (z8) store at 0x43b1 |
| `0x43b1` | `8803` | `ebe2` | AAudioStream_isContentSpatialized (z8) store at 0x43b1 |

### `libproxy_arm64_to_x86_64_libandroid.so`

In: `d9451d690dab0ca06a44ca8bfd30e57ce4f914d929494672c49b70e5fbc3e1c6`  
Out: `615a4ab361c179b5b141b3606e1b9a92f742d77a3c3a77f5e041d74176a5e3b7`

| Offset | Old bytes | New bytes | What |
|---|---|---|---|
| `0x82b0` | `8803` | `eb35` | AActivityManager_isUidActive (z8) store at 0x82b0 |
| `0x82e7` | `cccccccccccccccc` | `0fb6c0488903ebc3` | cave for AActivityManager_isUidActive (z8) store at 0x82b0 |
| `0x8783` | `cccccccccccccccc` | `0fb7c0488903eb19` | cave for AFont_getWeight (z16) store at 0x87a1 |
| `0x87a1` | `668903` | `ebe090` | AFont_getWeight (z16) store at 0x87a1 |
| `0x87c1` | `8803` | `eb72` | AFont_isItalic (z8) store at 0x87c1 |
| `0x8835` | `cccccccccccccccc` | `0fb6c0488903eb86` | cave for AFont_isItalic (z8) store at 0x87c1 |
| `0x9334` | `8803` | `eb3c` | ASensor_isDirectChannelTypeSupported (z8) store at 0x9334 |
| `0x9372` | `cccccccccccccccc` | `0fb6c0488903ebbc` | cave for ASensor_isDirectChannelTypeSupported (z8) store at 0x9334 |
| `0x984b` | `8803` | `eb07` | ATrace_isEnabled (z8) store at 0x984b |
| `0x9854` | `cccccccccccccccc` | `0fb6c0488903ebf1` | cave for ATrace_isEnabled (z8) store at 0x984b |

### `libproxy_arm64_to_x86_64_libbinder_ndk.so`

In: `88a825f7e224ed0eaf01263656f5bb0d6552814dac14a33c6ef3537560b48e33`  
Out: `5147ea5065be86c10b475490e833267fd157279d1d6b92251bfa2934ef70096d`

| Offset | Old bytes | New bytes | What |
|---|---|---|---|
| `0x40eb` | `8803` | `eb07` | ABinderProcess_isThreadPoolStarted (z8) store at 0x40eb |
| `0x40f4` | `cccccccccccccccc` | `0fb6c0488903ebf1` | cave for ABinderProcess_isThreadPoolStarted (z8) store at 0x40eb |
| `0x4102` | `cccccccccccccccc` | `0fb6c0488903eb18` | cave for ABinderProcess_setThreadPoolMaxThreadCount (z8) store at 0x4120 |
| `0x4120` | `8803` | `ebe0` | ABinderProcess_setThreadPoolMaxThreadCount (z8) store at 0x4120 |
| `0x4545` | `8803` | `eb2d` | AIBinder_Weak_lt (z8) store at 0x4545 |
| `0x4574` | `cccccccccccccccc` | `0fb6c0488903ebcb` | cave for AIBinder_Weak_lt (z8) store at 0x4545 |
| `0x45e4` | `cccccccccccccccc` | `0fb6c0488903eb37` | cave for AIBinder_isAlive (z8) store at 0x4621 |
| `0x4621` | `8803` | `ebc1` | AIBinder_isAlive (z8) store at 0x4621 |
| `0x4ba9` | `8803` | `eb07` | APersistableBundle_getBoolean (z8) store at 0x4ba9 |
| `0x4bb2` | `cccccccccccccccc` | `0fb6c0488903ebf1` | cave for APersistableBundle_getBoolean (z8) store at 0x4ba9 |
| `0x4e4f` | `8803` | `eb07` | AServiceManager_checkServiceAccess (z8) store at 0x4e4f |
| `0x4e58` | `cccccccccccccccc` | `0fb6c0488903ebf1` | cave for AServiceManager_checkServiceAccess (z8) store at 0x4e4f |

### `libproxy_arm64_to_x86_64_libc.so`

In: `58cf215c6b8b71575a5bafd26d2a2657d7c385a3be40c30e3606bcd6db53a65a`  
Out: `0c1af30bebb75d21fd99ca396f767b8dd3cad8cb7a1528c23f7471ac894e968c`

| Offset | Old bytes | New bytes | What |
|---|---|---|---|
| `0x82bc` | `8803` | `eb07` | __system_property_wait (z8) store at 0x82bc |
| `0x82c5` | `cccccccccccccccc` | `0fb6c0488903ebf1` | cave for __system_property_wait (z8) store at 0x82bc |
| `0x83c8` | `8803` | `eb07` | android_mallopt (z8) store at 0x83c8 |
| `0x83d1` | `cccccccccccccccc` | `0fb6c0488903ebf1` | cave for android_mallopt (z8) store at 0x83c8 |

### `libproxy_arm64_to_x86_64_libcamera2ndk.so`

In: `d9cd3676f50ab11bb8f4aeea22ad5c87d5c0587a8a6fb8fa1f54de07a7faa880`  
Out: `17d101880c8b89854ade6495bcb3024afebc2d000f7e1c5db08b47f3b606258d`

| Offset | Old bytes | New bytes | What |
|---|---|---|---|
| `0x4e59` | `8803` | `eb07` | ACameraMetadata_isLogicalMultiCamera (z8) store at 0x4e59 |
| `0x4e62` | `cccccccccccccccc` | `0fb6c0488903ebf1` | cave for ACameraMetadata_isLogicalMultiCamera (z8) store at 0x4e59 |

### `libproxy_arm64_to_x86_64_libjnigraphics.so`

In: `026bd1b0225ecd7fff65d1fdb45e2ccfe692c7eb7fd6e6240f978cb659accf0d`  
Out: `610d2a52f172b69b574233aed6797a850761c42edfa2f9b42f2529d27a5c8249`

| Offset | Old bytes | New bytes | What |
|---|---|---|---|
| `0x4151` | `8803` | `eb52` | AImageDecoderFrameInfo_hasAlphaWithinBounds (z8) store at 0x4151 |
| `0x41a5` | `cccccccccccccccc` | `0fb6c0488903eba6` | cave for AImageDecoderFrameInfo_hasAlphaWithinBounds (z8) store at 0x4151 |

### `libproxy_arm64_to_x86_64_libmediandk.so`

In: `9a5560285216014d9cdf71ace55f7c12d30c6ea70e63dc366cf4d646f630b008`  
Out: `07dca7853fbdaf945c7e4e5b065de4632f25ba734673c69f743e42b5b8d60f96`

| Offset | Old bytes | New bytes | What |
|---|---|---|---|
| `0x8475` | `cccccccccccccccc` | `0fb6c0488903eb15` | cave for AMediaCodecActionCode_isRecoverable (z8) store at 0x8490 |
| `0x8490` | `8803` | `ebe3` | AMediaCodecActionCode_isRecoverable (z8) store at 0x8490 |
| `0x8871` | `8803` | `eb30` | AMediaCrypto_isCryptoSchemeSupported (z8) store at 0x8871 |
| `0x88a3` | `cccccccccccccccc` | `0fb6c0488903ebc8` | cave for AMediaCrypto_isCryptoSchemeSupported (z8) store at 0x8871 |
| `0x8b16` | `cccccccccccccccc` | `0fb6c0488903eb19` | cave for AMediaDrm_isCryptoSchemeSupported (z8) store at 0x8b35 |
| `0x8b35` | `8803` | `ebdf` | AMediaDrm_isCryptoSchemeSupported (z8) store at 0x8b35 |
| `0x8e0d` | `8803` | `eb07` | AMediaFormat_getBuffer (z8) store at 0x8e0d |
| `0x8e16` | `cccccccccccccccc` | `0fb6c0488903ebf1` | cave for AMediaFormat_getBuffer (z8) store at 0x8e0d |
| `0x8e39` | `8803` | `eb07` | AMediaFormat_getDouble (z8) store at 0x8e39 |
| `0x8e42` | `cccccccccccccccc` | `0fb6c0488903ebf1` | cave for AMediaFormat_getDouble (z8) store at 0x8e39 |
| `0x8e75` | `8803` | `eb20` | AMediaFormat_getRect (z8) store at 0x8e75 |
| `0x8e97` | `cccccccccccccccc` | `0fb6c0488903ebd8` | cave for AMediaFormat_getRect (z8) store at 0x8e75 |

### `libproxy_arm64_to_x86_64_libnativehelper.so`

In: `e3b2e44c4b351a43ad6ba081901312476797176c2555a62cb1c993aa97ca8229`  
Out: `a6dd06d499ab2e4499832f7d5b9f337926281ba36e535ec8e32ee3c9af528325`

| Offset | Old bytes | New bytes | What |
|---|---|---|---|
| `0x4151` | `8803` | `eb22` | DlCloseLibrary (z8) store at 0x4151 |
| `0x4175` | `cccccccccccccccc` | `0fb6c0488903ebd6` | cave for DlCloseLibrary (z8) store at 0x4151 |
| `0x41d5` | `8803` | `eb11` | ExpandableStringAppend (z8) store at 0x41d5 |
| `0x41e8` | `cccccccccccccccc` | `0fb6c0488903ebe7` | cave for ExpandableStringAppend (z8) store at 0x41d5 |

### `libproxy_arm64_to_x86_64_libvulkan.so`

In: `c50c40ac700c7dbb93b6d41c1c1ae6047c8e263d103fbb0fc0bb656337b823d4`  
Out: `b7131bde485724632961ebca4ff4b76b398e96f30509103e159b25b13f0bb473`

| Offset | Old bytes | New bytes | What |
|---|---|---|---|
| `0x2f5fb` | `8803` | `eb07` | com_android_graphics_libvulkan_flags_ext_private_data_swapchain (z8) store at 0x2f5fb |
| `0x2f604` | `cccccccccccccccc` | `0fb6c0488903ebf1` | cave for com_android_graphics_libvulkan_flags_ext_private_data_swapchain (z8) store at 0x2f5fb |

