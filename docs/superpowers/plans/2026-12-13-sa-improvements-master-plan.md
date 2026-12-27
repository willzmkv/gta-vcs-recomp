# Plano Técnico Mestre — Port & Adaptação das Melhorias do GTA SA Recompiled para o GTA VCS Recompiled

> **Para os agentes de execução e auditoria:** Seguir rigorosamente `AGENTS.md` (Regra 1: toda mudança comportamental tem switch `VCS_*`/`PS2X_*` de fallback; Regra 2: hooks de funções recompiladas rodam *antes* da função original; `[gta-recomp]` + entrada em `docs/PS2RECOMP_PATCHES.md` para qualquer edição em `third_party/PS2Recomp`; conhecimento do jogo em `docs/game-internals.md`; zero arquivos de jogo/ISO/ELF/screenshots/generated no Git).
>
> **Fluxo obrigatório Implementador ↔ Auditor:**
> 1. Implementador executa uma **Task** por vez (menor unidade testável).
> 2. Roda build de desenvolvimento (`python tools/build.py --quick`) + verificadores unitários/paridade relevantes.
> 3. Envia ao **Agente Auditor** via `send_message` o escopo da Task, arquivos alterados, `git diff`, switches Regra 1 e evidências de teste.
> 4. O Auditor revisa código, invariantes (PS2 RAM split 32/128 MB, cbuffer layouts DXBC/SPIR-V, threads, Regra 1/2), e emite `APROVADO` ou `BLOQUEADO` com lista objetiva de correções.
> 5. Ao fechar cada **Frente**, compilar obrigatoriamente em **ThinLTO** (`python tools/build.py --opt lto`) e rodar a bateria completa de portões.

**Objetivo:** Incorporar sistematicamente ao **GTA: Vice City Stories Recompiled** (`D:\Games\vcs-agent`) as correções de runtime/GS/VIF, ganhos de performance, blindagens de estabilidade, melhorias de câmera/controles/gravação, ecossistema moderno de mods (Lua 5.4, instalador universal, saves `.psu`/`.max`/`.ps2`, desenho PC no host) e infraestrutura de diagnóstico/QA desenvolvidas no **GTA: San Andreas Recompiled** (`D:\Games\gta-sa-ps2-recompiled-main\gta-sa-ps2-recompiled-main`), preservando tudo o que o VCS já tem à frente (D3D12, `WorldArena` + Hi-Z Indirect, `vcs_rsl_render_native`, `vcs_renderer_native`, `vcs_collision_native`, `vcs_sound` sem IOP, DualSense, comparadores FPU `willzmkv#103`, frame pacing `PS2X_FRAME_LEAD=0`).

**Stack & Ambiente:** C++20, HLSL SM 5.1 (`tools/hlsl_dxbc.py` + `tools/hlsl_spirv.py`), D3D12, Vulkan 1.4/1.3, D3D11, SDL3, Python 3 (stdlib), Ninja + llvm-mingw Clang (`D:\Games\vcs-agent-build`). Shell: **Windows PowerShell 5.1** (usar `;` e checar `$LASTEXITCODE`, nunca `&&`/`||`).

---

## Pré-condição Obrigatória (Estado Atual da Árvore)

O repositório `D:\Games\vcs-agent` encontra-se no branch `exp/native-cxx` (32 commits à frente de `origin/exp/native-cxx`) com **32 arquivos modificados não commitados** referentes ao trabalho pós-M3/pacing/otimização e o relatório [HANDOFF_VISUAL_REGRESSIONS_2026-11-30.md](file:///D:/Games/vcs-agent/docs/HANDOFF_VISUAL_REGRESSIONS_2026-11-30.md). Além disso, `D:\Games\vcs-agent\generated\ee\` não está populado no worktree atual (portanto o primeiro `--opt lto` ou `--recompile-if-needed` precisará gerar/vincular `generated/ee/` se o usuário optar por rebuild completo).

**Decisão necessária antes da Frente 1:**
- Manter os 32 arquivos modificados na árvore de trabalho e auditar/corrigir as regressões da Frente 1 diretamente sobre eles (recomendado, pois várias correções do handoff de 30/11 já estão aplicadas nessa árvore — `buildHiZPyramid` em `gs_hw.cpp:4088-4149` já tem `uavBarrier`, e `stripRenderImpl` em `vcs_rsl_render_native.cpp:1971-2038` já executa `setAlphaTestBit`/`resetLights`/`invokeUvSetHook` sem retornos precoces), **ou** criar um commit de snapshot WIP (`wip: pre-sa-audit snapshot`) / branch derivado antes de editar.

---

## O Que NÃO Portar do SA (Invariantes do VCS a Preservar)

1. **Macros de comparação FPU (`PS2X_FPU_CMP_IEEE`):** Manter a implementação `willzmkv#103` do VCS em `ps2_runtime_macros.h:877-955` (cobre todos os 16 predicados COP1 + `MAX.S`/`MIN.S` + denormais, mais completa que a do SA).
2. **`nativePosition` homogêneo (`gs_draw.hlsl:106-120`):** Manter a projeção homogênea sem pré-divisão por `S.w` do VCS (já evita o artefato que exigiu `SA_NATIVE_WORLD_CLIPFIX` e `DEPTHPOP` no SA, onde `S.xyz / S.w` era truncado antes do clipping).
3. **Host Frame Pacing:** Manter `PS2X_PACING_STALL_FIX`, `PS2X_FRAME_LEAD=0` por padrão, `PS2X_PRE_PRESENT_GUARD`, e `waitNextFrame()` retornando `bool` de `g_atLead()` em `src/platform/platform_sdl3.cpp:744-769`.
4. **`PS2X_CHAIN_ASYNC`:** Não portar (desativado por padrão no próprio SA por race de memória reutilizada e incompatibilidade com `TagObserver` usado em `vcs_rsl_render_native.cpp`).
5. **Arquitetura Nativa VCS:** Preservar `vcs_sound.cpp` (sem IOP), `vcs_dualsense.cpp` + `ps2AudioAux*`, `PS2_RAM_SIZE (128 MB) / PS2_GUEST_RAM_SIZE (32 MB)` split, `logFolds()` QPC guard em `ps2_write_watch.cpp`, `gs_upload_cache.h`, `PS2X_VIF_CHECK=1`, e o fallback `curl.exe` Schannel em `tools/toolchain.py:982-1052`.

---

## Mapa de Frentes (Prioridade & Independência)

| Frente | Escopo | Custo de Build | Dependências |
|---|---|---|---|
| **Frente 1** | Correções críticas Core/GS/VIF + Regressões Visuais (Handoff 30/11) | Runtime + Shaders (~1–2 min) *(exceto `PS2_PEXEW` se incluir header gerado)* | Nenhuma — prioridade imediata |
| **Frente 2** | Performance: Cache de Texturas, Render Worker, DMA Polls, `register_split`, VU1 `@untimed`, FSR 1 | Runtime + Shaders + opcional Recompiler | Após Frente 1 verde |
| **Frente 3** | Estabilidade, Loading Rápido, Guardas (`physguard`/`spawnguard`/`rwcheck`), Áudio/IOP & Completude PS2Recomp | Runtime + IOP + opcional `--recompile` | Após Frente 1 |
| **Frente 4** | Controles, Câmera, Mapa, Pressão Analógica, `sa_photo`, `sa_record` (FFmpeg MP4) | `src/` + `Pad.cpp` (~1 min) | Nenhuma estrita |
| **Frente 5** | Mods: Instalador C++ (`.zip/.7z/.rar`), **Lua 5.4**, `sa_modsettings`, `rwconv` fixes / `sa_moddraw` no host, `sa_sfxmod`/`sa_texmod`/`sa_textmod`, Saves `.psu/.max/.ps2` & Perfis | `src/` + `launcher/` + `third_party/lua` | Alinhar com Milestone 2.0.0 (`#48`-`#53`) |
| **Frente 6** | Launcher (`i18n`, Linux clipboard, `tasklog`, offline), Diagnóstico (`sa_diag`, F9 Bugshot, `scrub`/`bundle`) & QA (`slots.py`, `backend_parity.py`, `shaderc.py`, `tests/`) | `src/debug/` + `launcher/` + `tools/` | Contínua |

---

# FRENTE 1 — Correções Críticas de Core/GS/VIF & Regressões Visuais

> **Meta:** Fechar todas as pendências de [HANDOFF_VISUAL_REGRESSIONS_2026-11-30.md](file:///D:/Games/vcs-agent/docs/HANDOFF_VISUAL_REGRESSIONS_2026-11-30.md) (incluindo `DIFF #9/#10 fn=0x0039EC18` e auditoria da árvore suja) e aplicar os bugfixes imediatos de Runtime/GS/VIF/RHI identificados no SA, atingindo `0 diffs` de paridade e zero regressões em D3D12, Vulkan e D3D11.
>
> **Regra de documentação:** Toda edição em `third_party/PS2Recomp/` nesta Frente deve receber tag `[gta-recomp]` e entrada correspondente em `docs/PS2RECOMP_PATCHES.md`.

### Task 1.0: Auditar Working Tree Pós-M3 + Fechar `DIFF #9/#10` (`0x0039EC18`)

**Contexto verificado:** `buildHiZPyramid` (`gs_hw.cpp:4088-4149`) e `stripRenderImpl` (`vcs_rsl_render_native.cpp:1971-2038`) já contêm os fixes parciais na árvore suja, porém o handoff de 30/11 registra: (a) `DIFF #9/#10` em `fn=0x0039EC18` (`atomicRenderImpl`, `vcs_rsl_render_native.cpp:2040, 2960-2970`) sob `VCS_NATIVE_RSL_RENDER_VERIFY=1`, e (b) 3 itens não auditados em `gs_hw.cpp` / `rhi_d3d12.cpp`.

**Arquivos:**
- Auditar / Modificar: `src/game/vcs_rsl_render_native.cpp` (`0x0039EC18`), `third_party/PS2Recomp/ps2xRuntime/src/lib/gs/gs_hw.cpp`, `src/rhi/d3d12/rhi_d3d12.cpp`
- Documentar: `docs/PS2RECOMP_PATCHES.md` e `docs/game-internals.md`

- [ ] **Step 1: Isolar e zerar `DIFF #9/#10 fn=0x0039EC18`**
  Executar `VCS_NATIVE_RSL_RENDER_VERIFY=1` para capturar o dump exato do diff remanescente em `atomicRenderImpl` (`0x0039EC18`), corrigir mantendo switch Regra 1 e confirmar `0 diffs`.
- [ ] **Step 2: Auditar barreiras e estruturas pós-M3 da working tree**
  Verificar em código + `PS2X_RHI_DEBUG=1`: (1) se `rhi::D3D12::uavBarrier` (`rhi_d3d12.cpp:2070-2090`) diferido exige `flushBarriers()` antes de copy/dispatch; (2) consistência de `m_pageWriteSeq` vs `overlapsRenderTarget`/`UploadImage` e limpeza aos `65536` de `m_mergeRing` / `trimBindlessPool` em `gs_hw.cpp`.

---

### Task 1.1: Corrigir máscara do `PS2_PEXEW` (`ps2_runtime_macros.h`) + Self-test

**Problema:** `PS2_PEXEW` em `third_party/PS2Recomp/ps2xRuntime/include/ps2_runtime_macros.h:1041` usa `_MM_SHUFFLE(2, 3, 0, 1)` (troca `[w2,w3,w0,w1]`), enquanto a instrução MMI `PEXEW rd, rs` do R5900 troca apenas as palavras pares `0 ↔ 2` mantendo `1` e `3` (`[w3,w0,w1,w2]` = `_MM_SHUFFLE(3, 0, 1, 2)`).
**Custo de build:** Editar `ps2_runtime_macros.h` força recompilação dos TUs em `generated/ee/` (~6–10 min em `--quick` ou `lto`, após `generated/ee/` existir). Como `PS2X_BUILD_TEST` é forçado `OFF` em `CMakeLists.txt:18`, `src/debug/selftest.cpp` (`checkMmi()`) é o executor ativo desta verificação até Task 6.5 (ou até habilitar `PS2X_BUILD_TEST`).

**Arquivos:**
- Modificar: `third_party/PS2Recomp/ps2xRuntime/include/ps2_runtime_macros.h:1040-1042`
- Modificar: `src/debug/selftest.cpp` (adicionar caso de teste em `checkMmi()`)
- Documentar: `docs/PS2RECOMP_PATCHES.md`

- [ ] **Step 1: Adicionar verificação escalar de `PS2_PEXEW` em `src/debug/selftest.cpp`**
  Em `checkMmi()` (`src/debug/selftest.cpp:48+`), adicionar teste comparando `PS2_PEXEW(toVec(x))` contra modelo escalar `{x.w[2], x.w[1], x.w[0], x.w[3]}` sobre 64 entradas determinísticas (incluindo `{0x11223344, 0x55667788, 0x99AABBCC, 0xDDEEFF00}`).
- [ ] **Step 2: Aplicar fix com fallback Regra 1 em `ps2_runtime_macros.h`**
  ```cpp
  // [gta-recomp] [sa] PEXEW swaps word 0 <-> word 2 keeping 1 and 3: [w3, w0, w1, w2].
  // PS2X_PEXEW_LEGACY=1 (compile-time -DPS2X_PEXEW_LEGACY=1) restores old shuffle if needed for A/B.
  #if defined(PS2X_PEXEW_LEGACY) && PS2X_PEXEW_LEGACY
  #define PS2_PEXEW(rs) _mm_shuffle_epi32(rs, _MM_SHUFFLE(2, 3, 0, 1))
  #else
  #define PS2_PEXEW(rs) _mm_shuffle_epi32(rs, _MM_SHUFFLE(3, 0, 1, 2))
  #endif
  ```
- [ ] **Step 3: Validar**
  `python tools/build.py --quick` (agrupado com headers de runtime da Frente 1 caso `generated/ee/` esteja sendo compilado); rodar `VCS_SELFTEST=1` verificando `[selftest] 0 failure(s)` + capturar `scenes.py compare REF NEW` para registrar eventual diferença de cor em pacotes PS2All.

---

### Task 1.2: Corrigir `SetupThread(stack == 0xFFFFFFFFu)` preservando `PS2_GUEST_RAM_SIZE`

**Problema:** Em `third_party/PS2Recomp/ps2xRuntime/src/lib/Kernel/Syscalls/System.cpp:492-535`, quando `stack == 0xFFFFFFFFu`, o código atual faz `sp = PS2_GUEST_RAM_SIZE - requestedSize; initialStack = sp;`, colocando `$sp` na **base** em vez do topo, fazendo a stack crescer para baixo fora da região `[PS2_GUEST_RAM_SIZE - requestedSize, PS2_GUEST_RAM_SIZE)`.
**Invariante crítica VCS:** **NUNCA** usar `PS2_RAM_SIZE` (128 MB) aqui; usar `PS2_GUEST_RAM_SIZE` (32 MB) conforme o layout de `src/game/vcs_memory.cpp`.

**Arquivos:**
- Modificar: `third_party/PS2Recomp/ps2xRuntime/src/lib/Kernel/Syscalls/System.cpp:487-535`
- Modificar: `src/debug/selftest.cpp` (validação em runtime do contrato `SetupThread`)
- Documentar: `docs/PS2RECOMP_PATCHES.md`

- [ ] **Step 1: Atualizar `SetupThread` em `System.cpp`**
  ```cpp
  if (stack == 0xFFFFFFFFu)
  {
      const bool legacyBaseSp = [] {
          const char *e = std::getenv("PS2X_SETUPTHREAD_LOW_SP");
          return e && e[0] == '1';
      }();
      sp = PS2_GUEST_RAM_SIZE;
      initialStack = sp & ~0xFu;
      if (stackSizeSigned > 0)
      {
          const uint32_t requestedSize = static_cast<uint32_t>(stackSizeSigned);
          if (requestedSize < PS2_GUEST_RAM_SIZE)
          {
              // [gta-recomp] [sa] Stack occupies [PS2_GUEST_RAM_SIZE - size, PS2_GUEST_RAM_SIZE):
              // initialStack is the low base; $sp starts at the top (PS2_GUEST_RAM_SIZE) and grows downward.
              initialStack = (PS2_GUEST_RAM_SIZE - requestedSize) & ~0xFu;
              if (legacyBaseSp)
                  sp = initialStack;
          }
      }
  }
  else if (stack != 0u)
  {
      sp = (stackSizeSigned > 0) ? (stack + static_cast<uint32_t>(stackSizeSigned)) : stack;
      initialStack = stack;
  }
  sp &= ~0xFu;
  ```
- [ ] **Step 2: Adicionar sanity check no `selftest.cpp` (e em `ps2xTest` quando habilitado)**
  Testar `SetupThread` com `stack = 0xFFFFFFFFu`, `stackSize = 0x4000u` (e caso de borda `stackSize >= PS2_GUEST_RAM_SIZE`): verificar retorno `$v0 == (PS2_GUEST_RAM_SIZE & ~0xFu)` e `status.stack == (PS2_GUEST_RAM_SIZE - 0x4000u) & ~0xFu`.

---

### Task 1.3: Corrigir GIFtag `NLOOP=0` com `FLG=3` residual (VIF1 & VU1)

**Problema:** Em `ps2_vif1_interpreter.cpp:95-117` (`pendingGifImageQwc`) e `ps2_vu1_core.cpp:1132-1144` (`progressXgkick`), um GIFtag com `nloop == 0u` (ex.: tag EOP final cujo `FLG` ficou `3` em memória) cai no ramo `else` e retorna `0` / emite erro `0xFFFFFFF8`. Pela spec do GS/GIF, `NLOOP == 0` implica **0 qwords de payload** independente de `FLG`/`NREG`.

**Arquivos:**
- Modificar: `third_party/PS2Recomp/ps2xRuntime/src/lib/ps2_vif1_interpreter.cpp:95-118`
- Modificar: `third_party/PS2Recomp/ps2xRuntime/src/lib/vu/ps2_vu1_core.cpp:1132-1144`
- Documentar: `docs/PS2RECOMP_PATCHES.md`

- [ ] **Step 1: Atualizar `pendingGifImageQwc` e `progressXgkick`**
  Inserir antes do `if (flg == 0u)` / `if (format == 0u)` em ambos os arquivos, tomando cuidado de encadear **`else if`** no VU1 (onde `tagBytes` começa em `16u` e o `else` final chama `reportReservedInstruction(false, 0xFFFFFFF8u)`):
  ```cpp
  static const bool strictNloop0 = [] {
      const char *e = std::getenv("PS2X_GIF_NLOOP0_LEGACY");
      return !(e && e[0] == '1');
  }();
  // Em ps2_vif1_interpreter.cpp:
  if (strictNloop0 && nloop == 0u)
      payloadBytes = 0u;
  else if (flg == 0u) ...
  // Em ps2_vu1_core.cpp (tagBytes = 16u; encadear com else if!):
  if (strictNloop0 && nloop == 0u)
      tagBytes = 16u;
  else if (format == 0u) ...
  ```
- [ ] **Step 2: Testar**
  Construir com `--quick` e rodar `VCS_SELFTEST=1` + missão/cutscene check garantindo zero erros `0xFFFFFFF8` novos.

---

### Task 1.4: Corrigir `WorldArena` textura nula virando bloco preto + `m_bindMemo` `uBits >= tBits` (Regressão #1)

**Problema observado no código do VCS:**
1. Em `third_party/PS2Recomp/ps2xRuntime/src/lib/gs/gs_hw.cpp:3859-3867` (`prepareArenaBatch`):
   ```cpp
   if (n.s.tme)
   {
       texInfo = resolveNonRtTex(n.s.texKey, true);
       if (texInfo.tex && texInfo.bindlessSlot == 0u)
       {
           pc.fallbackReason = 5u;
           continue;
       }
   }
   ```
   Se `texInfo.tex == nullptr` (cache miss / textura não resolvida), o `if` não dispara e `cm.texSlot` fica `0u` (textura dummy 1x1 preta!), desenhando blocos de chão pretos/sem textura.
2. Em `gs_hw.cpp:8609-8611` (`m_bindMemo`), o check de reuso cross-format faz `(u.dpsm != t.psm || (u.dbw == t.tbw && u.w >= d.textureWidth && u.h >= d.textureHeight))` sem verificar `uBits >= tBits` (que existe em `bindTextureUncached` na linha `8911-8913`), permitindo falso cache hit quando um upload menor precede uma textura maior.

**Arquivos:**
- Modificar: `third_party/PS2Recomp/ps2xRuntime/src/lib/gs/gs_hw.cpp:1696`, `3858-3868`, `5198-5232`, `8606-8617`
- Documentar: `docs/PS2RECOMP_PATCHES.md` (`[gta-recomp]`)

- [ ] **Step 1: Corrigir fallback de textura nula no `prepareArenaBatch` (e criação em `TexCreate`)**
  ```cpp
  if (n.s.tme)
  {
      texInfo = resolveNonRtTex(n.s.texKey, true);
      if (!texInfo.tex || texInfo.bindlessSlot == 0u)
      {
          pc.fallbackReason = 5u; // textura ausente, criação falhou ou Set 1 bindless cheio -> fallback seguro
          continue;
      }
  }
  ```
  *(Usar os contadores reais de fallback em `m_arenaFallbackByReason[1..6]` impressos em `logArenaStatsIfEnabled()` — `gs_hw.cpp:5198-5232` — adicionando subcontador separando `!texInfo.tex` vs `bindlessSlot == 0u` quando `PS2X_HW_ARENA_STATS=1`, e garantir em `CmdType::TexCreate` (`L1696`) tratamento limpo caso `createTexture*` falhe.)*
- [ ] **Step 2: Alinhar `m_bindMemo` com `uBits >= tBits`**
  Em `gs_hw.cpp:8606-8617`, calcular `uBits` e `tBits` via `transferBitsPerPixel` e exigir `tBits != 0u && uBits >= tBits` sempre que `u.dpsm != t.psm` (com guard `PS2X_HW_BINDMEMO_BITS=0` para A/B).
- [ ] **Step 3: Validar**
  Testar estresse em Little Havana / Ocean Drive com `PS2X_HW_ARENA_STATS=1` verificando zero blocos pretos sem textura tanto em Vulkan quanto em D3D12.

---

### Task 1.5: Corrigir ordenação de translucidez/cutout no `tryExecuteIndirectWorldRun` & Multi-Batch Hi-Z (Regressões #2 e #3)

**Problema observado em `gs_hw.cpp:4271-4495`:**
1. `tryExecuteIndirectWorldRun` agrupa todos os sub-draws `VcsWorld` contíguos em até 16 `buckets[]` e executa **todos os buckets** no Pass 1 (`L4450`), gera o Hi-Z (`L4452`) e depois executa os chunks que falharam o histórico de visibilidade no Pass 2 (`L4486`). Quando portas/cercas transparentes (`b.enable == true`) ou os dois passes de `PS2X_HW_CUTOUT_TWOPASS` (`L3776-3789`, `pk.subCount > 1u`) entram no mesmo run de `twoPassHiZ`, passes transparentes do Pass 1 desenham **antes** de prédios opacos do Pass 2, e franjas alpha de folhas/cercas são reordenadas fora da ordem original do frame.
2. Quando ocorre mais de 1 run indireto sobre o mesmo `batchDepth`, o 2º batch cai em `singlePassHiZ` (`L4366`) usando o Hi-Z parcial do 1º batch e pula `dispatchUpdateVis` (`L4489-4496`, que hoje só roda quando `m_hizFreezeCollecting && m_frameHiZBuilt`), corrompendo o histórico `m_visHistoryBuf`.

**Arquivos:**
- Modificar: `third_party/PS2Recomp/ps2xRuntime/src/lib/gs/gs_hw.cpp:3461-3471`, `3776-3789`, `3895-3922`, `4260-4496`
- Modificar (se necessário para stats): `third_party/PS2Recomp/ps2xRuntime/include/runtime/gs/gs_hw.h`
- Documentar: `docs/PS2RECOMP_PATCHES.md` (`[gta-recomp]`)

- [ ] **Step 1: Isolar draws transparentes/multi-pass fora do run Hi-Z 2-pass**
  *(Nota: `ArenaSubDraw` em `gs_hw.cpp:3461-3471` possui apenas `chunkId`, `visSlot`, `blend`, `mask`, `depthOn`, `ztst`, `zwrite`, `sampleMode` — **não existe `sub.afail`**.)*
  Em `tryExecuteIndirectWorldRun` (`gs_hw.cpp:4271-4325`), adicionar verificação antes de aceitar o comando `k`:
  - Se `pk.subCount > 1u` (inclui split de `afail != 0u` / `cutoutTwoPass`), ou qualquer `ArenaSubDraw` de `pk` tiver `sub.blend.enable` ou `!sub.zwrite` (alternativamente adicionar `uint8_t afail = 0;` em `ArenaSubDraw` preenchido em `appendSub` `L3895-3922` / checar `nk.s.afail != 0u`), **não** misturar com o run 2-pass Hi-Z (quebrar o run com `break;` se já houver `activeCmds > 0`, ou retornar `false` se for o primeiro comando — deixando o caminho M2 `drawArenaSubDraw` em ordem exata, atrás do switch `PS2X_HW_INDIRECT_ALPHA=1` para A/B!).
  - Manter apenas sub-draws **estritamente opacos / alpha-test simples em passe único com `zwrite == true` e `!sub.blend.enable`** no pipeline Hi-Z Indirect.
- [ ] **Step 2: Auditar e corrigir `PS2X_HW_CUTOUT_TWOPASS` em `resolveAlphaAndBlend` (`gs_hw.cpp:3776-3789`)**
  Verificar em cena real (`PS2X_HW_CUTOUT_TWOPASS=0` vs `1`) se portas/cercas translúcidas com `fge && ate && abe && zwrite` estão sendo capturadas pelo filtro `s.aref < 112u && texMinAlpha < 96u`. Restringir `cutoutTwoPass` (se confirmado em A/B) para não alterar `atst/aref` de draws que dependem do alpha original (ou desabilitar `cutoutTwoPass` por padrão se `PS2X_HW_ALPHA_FIX` sozinho já resolver as palmeiras sem artefatos em portas, preservando o env switch).
- [ ] **Step 3: Corrigir `singlePassHiZ` / multi-batch `m_visHistoryBuf`**
  Quando `singlePassHiZ` for verdadeiro (`L4366`, `L4489-4496`), garantir que `dispatchUpdateVis` também rode ao final (fora do filtro `m_hizFreezeCollecting`, sob guard `PS2X_HW_HIZ_MULTIBATCH=1`) ou forçar `twoPassHiZ` apenas no run principal de mundo (`totalCands >= minCmds` maior).
- [ ] **Step 4: Validar**
  Capturar PNGs reais (com `VCS_FULLSCREEN=1` / resolução 3840x1620 / Vulkan e D3D12) na rota do usuário (`Little Havana` / `Downtown` / `Safehouse`), inspecionando portas, cercas e árvores com `read_file` antes vs depois e comparando com `PS2X_GPU_CULL=0` e `PS2X_GPU_DRIVEN=0`.

---

### Task 1.6: Portar Blends (`SA_DARKEN_EXACT`, `SA_GRAIN_BLEND`, `DstColor`, `toSingleSource`), Sampling `PSMZ*`, `SA_FEEDBACK_SPLIT` & `SA_SHADOW_ZBIAS`

**Arquivos:**
- Modificar: `src/rhi/rhi.h:164-176` (`BlendFactor::DstColor`), `src/rhi/d3d12/rhi_d3d12.cpp:166-179`, `src/rhi/d3d11/rhi_d3d11.cpp:193-206`, `src/rhi/vulkan/rhi_vulkan.cpp:217-230`, `src/rhi/null/rhi_null.cpp`
- Modificar: `third_party/PS2Recomp/ps2xRuntime/src/lib/gs/gs_hw.cpp` (`HwState::zFar`, `drawPipelineKey` 64-bit, `drawPipeline` `srcAlpha`/`dstAlpha`/`constant`, `gsBlend`, `bindTextureUncached`, loop de `execute()` em `feedbackSplit`, `prepareArenaBatch` fallback p/ `b.pre`/`b.post`, `filterDest.w`)
- Modificar: `src/render/shaders/gs_draw.hlsl` (`vs_main` z-bias em `filterDest.w`, `shadePixel` premul 3/4/5, `DUAL_SOURCE == 2`)
- Modificar: `src/render/CMakeLists.txt` e `src/render/gs_shaders.{h,cpp}` (variantes `DUAL_SOURCE=2` para `drawPS` e `worldArenaPS` em DXBC e SPIR-V)
- Documentar: `docs/PS2RECOMP_PATCHES.md` (`[gta-recomp]`)

- [ ] **Step 1: Estender RHI com `BlendFactor::DstColor` nos 4 backends (incluindo D3D12)**
  Adicionar `DstColor` ao `enum class BlendFactor` em `src/rhi/rhi.h:164-176` e mapear em `d3d11`, `vulkan`, `null` e **especialmente `src/rhi/d3d12/rhi_d3d12.cpp:166-179`** (`D3D12_BLEND_DEST_COLOR`, já que o SA não possui D3D12).
- [ ] **Step 2: Portar `SA_DARKEN_EXACT`, `SA_GRAIN_BLEND`, `toSingleSource` e `drawPipelineKey` 64-bit**
  - Ampliar `drawPipelineKey` (`gs_hw.cpp:2527-2536`) de `uint32_t` para `uint64_t` (pois bits `0..27` já estão quase esgotados) para comportar `DUAL_SOURCE` 0/1/2 + `srcAlpha`/`dstAlpha`.
  - Atualizar `drawPipeline` (`gs_hw.cpp:2614-2615`) para ler `b.srcAlpha`/`b.dstAlpha` (em vez de `One`/`Zero` hardcoded) e aplicar `setBlendConstant` quando `cInAlpha` / constante de blend for usada por `toSingleSource` (`PS2X_NO_DUAL_SOURCE=1`).
  - Em `gsBlend` (`gs_hw.cpp:1342-1368`), adicionar `A=1, B=0, D=1` (`VCS_DARKEN_EXACT`, default `1`) e `A=1, B=2, D=1` (`VCS_GRAIN_BLEND`, default `3`: `b.premul = 3; src = DstColor; dst = One`), além de `premul = 3/4/5` em `gs_draw.hlsl:635-636` e variantes `DUAL_SOURCE=2` em `src/render/CMakeLists.txt` + `gs_shaders.{h,cpp}` (cobrir `drawPS`, `drawPSNoDepth` e `worldArenaPS`).
  - Em `prepareArenaBatch` (`gs_hw.cpp:3906-3922`), se um draw `VcsWorld` produzir `b.pre` ou `b.post` (ex.: `SA_DARKEN_EXACT`), enviar ao fallback legado (`pc.fallbackReason`) para não ignorar os subpasses extras.
- [ ] **Step 3: Aceitar formatos `Z` como textura em `bindTextureUncached` (`gs_hw.cpp:8852`)**
  Estender o `if` para incluir `t.psm == GS_PSM_Z32 || t.psm == GS_PSM_Z24 || t.psm == GS_PSM_Z16 || t.psm == GS_PSM_Z16S` (com fallback `PS2X_HW_Z_TEX=0`).
- [ ] **Step 4: Portar `SA_FEEDBACK_SPLIT` (`VCS_FEEDBACK_SPLIT=0` desativa)**
  No executor de draws de `gs_hw.cpp:1795`, quando `ds.tme && ds.texIsRt && ds.rtFbp == ds.fbp && count > 6u && count % 6u == 0u`, dividir em chamadas de 6 vértices **preservando o 6º argumento `f.draws[c.index].minVertAlpha`**.
- [ ] **Step 5: Portar `SA_SHADOW_ZBIAS` com `s.zFar` em `HwState` e `filterDest.w`**
  - **ATENÇÃO CRÍTICA 1 (`s.zFar`):** Adicionar `uint8_t zFar;` em `HwState` (`gs_hw.cpp:543-560`, preenchido junto ao cálculo local `far` ao redor de `gs_hw.cpp:5953`, espelhando `SA/gs_hw.cpp:6155`), restringindo o z-bias a `!s.zFar` (`VCS_SHADOW_ZBIAS_2D=1` para sobrescrever) — sem isso, o radar 2D fica quadrado!
  - **ATENÇÃO CRÍTICA 2 (`filterDest.w` vs `.z`):** No VCS, `filterDest.z` já é lido por `cutoutTwoPass` (`gs_draw.hlsl:658, 681` -> `p.filterDestZ`). Colocar `shadowZBias` em **`filterDest.w`** (hoje livre em `Draw` cbuffer `gs_draw.hlsl:46`), somando em `vs_main` (`gs_draw.hlsl:78`: `saturate(i.pos.z + filterDest.w)`), atrás de `VCS_SHADOW_ZBIAS` (default `128.0f`, `0` desativa).
  - *(Nota sobre `SA_DISPLAY_DITHER`: diferente do SA, o framebuffer principal do VCS usa `CT32` sem dithering conforme `docs/game-internals.md:980-986`, e `to16Bit` exigiria `int4 dstFormat` com 64 bits de `DIMX` + `float4 dstScale`, não `fogColor.w`. Portanto `SA_DISPLAY_DITHER` fica **omitido** salvo se investigação de RTs `CT16/CT16S` do VCS demonstrar necessidade real em passo separado.)*
- [ ] **Step 6: Portão de Saída da Frente 1 (`--opt lto`)**
  Compilar com `python tools/build.py --opt lto`. Rodar:
  - `VCS_SELFTEST=1 PS2X_RHI_DEBUG=1` em **D3D12** e **Vulkan** (`0 failure(s)`, `0` warnings de validation/debug layer).
  - `VCS_NATIVE_RSL_RENDER_VERIFY=1` (`0 diffs` após Task 1.0).
  - Capturar referência/novo e comparar:
    `python tools/scenes.py capture build/scenes/frente1 --hidden; python tools/scenes.py compare build/scenes/reference build/scenes/frente1` (`8/8 ok`)
  - `python tools/cutscene_check.py`, `python tools/hdworld_missions.py` (`result.json` com `passed: true`), `python tools/fire_check.py` (`PASS`), e inspeção visual direta (D3D12 e Vulkan, 4K/widescreen) confirmando eliminação das regressões do handoff de 30/11.
  - Solicitar revisão completa do **Agente Auditor** antes de avançar para a Frente 2.

---

# FRENTE 2 — Performance: Cache de Texturas, Render Worker, DMA Polls, `register_split`, VU1 `@untimed` & FSR 1

> **Meta:** Cortar churn de decodificação de texturas, contenção de locks no `RenderWorker` / `GS`, stalls de I/O polling do RenderWare na `GameThread`, tempo de compilação do `register_functions.cpp`, e adicionar upscaling espacial portátil FSR 1.

### Task 2.1: Reduzir churn de texturas (`SA_TEXKEY_ANYADDR`, `SA_TEXKEY_ORIGIN`, `SA_ANISO_3D`, `SA_TEX1_MIPS`)

**Arquivos:**
- Modificar: `third_party/PS2Recomp/ps2xRuntime/include/runtime/gs/gs_types.h`, `src/lib/gs/gs_frontend.cpp` (extrair `MMIN`/`MXL`/`K` de `GS_REG_TEX1_1/2` -> `GSDrawState` -> `HwState::filterSpare`)
- Modificar: `third_party/PS2Recomp/ps2xRuntime/src/lib/gs/gs_hw.cpp` (`bindTextureUncached` ~L8879-8930, `resolveSamplersAndFillConstants` ~L3589-3600, `UploadInfo` / `m_uploadAtOrigin`, `tex1mips` control command, `dstScale`)
- Modificar: `src/render/shaders/gs_draw.hlsl` (adicionar `float4 dstScale;` em `cbuffer Draw` — pois `rtOrigin` já usa todos os 4 canais `xy/z/w` — e usar `SampleBias` para `SAMPLE_MODE == 0/4`)
- Documentar: `docs/PS2RECOMP_PATCHES.md` (`[gta-recomp]`)

- [ ] **Step 1: `VCS_TEXKEY_ANYADDR` (baseado em `SA_TEXKEY_ANYADDR`, default `1`)**
  Em `bindTextureUncached` (`gs_hw.cpp:8880-8920`), calcular `contentBase` sem `t.tbp0` (mantendo `tbw`, `psm`, `w`, `h`, `texa`, `clutHash`) quando `contentKeyed == true`. Manter `VCS_TEXKEY_ANYADDR=0` como fallback Regra 1.
- [ ] **Step 2: `m_uploadAtOrigin` (`VCS_TEXKEY_ORIGIN=0` desativa)**
  *(Nota técnica: diferente do SA, `UploadInfo` no VCS usa `first`/`pages`/`writeSeq` + `pagesUntouched`, não `blocks`/`blockGens`.)* Ao implementar `m_uploadAtOrigin`, escolher entre estender `UploadInfo` com rastreamento de blocos/gerações por upload (como `SA/gs_hw.cpp:9081-9091`) ou indexar em `m_uploadAtOrigin` usando `pagesUntouched(first, last, writeSeq)`, preservando o último upload `(x=0, y=0)` quando um upload parcial subsequente (ex.: CLUT na segunda metade) sobrescreve `tbp0`.
- [ ] **Step 3: `VCS_ANISO_3D` + `VCS_TEX1_MIPS`**
  - Em `gs_hw.cpp` (`resolveSamplersAndFillConstants`), aplicar `m_anisoSampler` somente quando `native || (s.zte && s.ztst >= 2u)` (`VCS_ANISO_3D=0` reverte para todo `s.linear`), mantendo HUD/2D nítido.
  - Propagar `GS_REG_TEX1_1/2` (`MMIN`/`MXL`/`K`) até `HwState::filterSpare`, preencher `c.dstScale[2] = float(int8_t(s.filterSpare)) * 0.5f` em `cbuffer Draw`, e passar como `mipBias` para `SampleBias` em `gs_draw.hlsl` (`VCS_TEX1_MIPS=0` desativa; `tex1mips 0|1` no canal de controle).
- [ ] **Step 4: Medir**
  Medir `tex_kb`, `tex_decode_us` e `gs_ms` com `PS2X_HW_UPSTATS=1` em `tools/cruise.py` e `tools/bench_avenue.py` (A/B com `--opt lto`) + `tools/scenes.py compare`.

---

### Task 2.2: Contenção do Render Worker & GS Stage (`PS2X_GS_BATCH`, `PS2X_GS_HOLD`, `m_clutDirtyChunks`)

**Arquivos:**
- Modificar: `third_party/PS2Recomp/ps2xRuntime/src/lib/ps2_render_worker.cpp` & `include/runtime/ps2_render_worker.h`
- Modificar: `third_party/PS2Recomp/ps2xRuntime/src/lib/gs/gs_frontend.cpp`
- Modificar (opcional após profile): `third_party/PS2Recomp/ps2xRuntime/src/lib/gs/gs_cpu_backend.cpp` & `include/runtime/gs/gs_cpu_backend.h`
- Documentar: `docs/PS2RECOMP_PATCHES.md` (`[gta-recomp]`)

- [ ] **Step 1: Batching & separação de cache lines no `ps2_render_worker.cpp`**
  - Alinhar índices produtor/consumidor (`alignas(64)`) para evitar false sharing entre `GameThread` e `RenderWorker`.
  - Publicar registros no ring em lotes de `PS2X_GS_BATCH` (default `32`, `1` = comportamento anterior), acordando a thread consumidora uma vez por lote ou no `flush`/fence.
  - Em `gs_frontend.cpp`, reter `m_stateMutex` por lote de `PS2X_GS_HOLD` (default `32`) registros sob `setGsPauseHandler`, evitando 1 lock/unlock por kick.
- [ ] **Step 2: Avaliar `m_clutDirtyChunks` após profile (`gs_cpu_backend.cpp:1379-1414`)**
  *(Nota: o VCS **já usa XXH3** via `render::textureHash(m_clut.data(), 1024)` custando ~`0.06%` segundo `PS2RECOMP_PATCHES.md:261`.)* Medir com `PS2X_PROFILE` antes de portar `m_clutDirtyChunks` para confirmar se o custo residual da CLUT justifica o bitmask de 32 bytes (`PS2X_CLUT_DIRTY_CHUNKS=0`).
- [ ] **Step 3: Medir**
  Comparar `worker_ms` e `game_ms` em `tools/bench_avenue.py` (`--rounds 2`) e `VCS_SELFTEST=1`.

---

### Task 2.3: Eliminar Polls Síncronos de DMA I/O (`addIoReadAtPc` / `addIoStorePostedAtPc`)

**Objetivo:** Evitar que loops de polling 32-bit do RenderWare (`VIF1_STAT`, `GIF_STAT`, `FQC`, `GIF_MODE`) disparem `ps2_render_worker::fence` na `GameThread` (no SA economizou 90–130 ms/s).
*(Nota: `VCS` já possui `addCsrReadWithoutFence` para `GS CSR` 64-bit em `ps2_runtime.cpp:2902`, faltando a contraparte 32-bit de VIF1/GIF.)*

**Arquivos:**
- Modificar: `third_party/PS2Recomp/ps2xRuntime/include/ps2_runtime.h` & `src/lib/ps2_runtime.cpp:2887-2967`
- Modificar: `third_party/PS2Recomp/ps2xRuntime/include/runtime/ps2_memory.h` & `src/lib/ps2_memory.cpp` (`postIORegisterStore` / `reserveIORegister`)
- Modificar: `src/game/vcs_overrides.cpp` (registrar os PCs exatos de poll do VCS após rastreio com `PS2X_RENDER_THREAD_LOG=1`)

- [ ] **Step 1: Instrumentar no VCS quais PCs causam fences em `RenderWorker`**
  Rodar sessão curta com `PS2X_RENDER_THREAD_LOG=1` em Little Havana para listar os PCs reais de `VIF1_STAT` (`0x10003C00`), `GIF_STAT` (`0x10003020`), `GIF_MODE` (`0x10003010`) no ELF do VCS (`SLUS-21590`) e documentar em `docs/game-internals.md`.
- [ ] **Step 2: Portar `addIoReadAtPc` e `addIoStorePostedAtPc` no runtime**
  Replicar o mecanismo exato de `SA/ps2_runtime.cpp:3236, 3308` com switch `VCS_DMA_POLL_FENCE=1` restaurando fences originais.
- [ ] **Step 3: Validar**
  Medir `PS2X_RENDER_THREAD_LOG=1` (fences → 0), `bench_avenue.py` e `scenes.py compare`.

---

### Task 2.4: Deduplicação de Present (`SA_PRESENT_DEDUP`) & Otimizações Vulkan (`SA_VK_EARLY_SUBMIT` + Pipeline Cache)

**Arquivos:**
- Modificar: `third_party/PS2Recomp/ps2xRuntime/src/lib/ps2_runtime.cpp` (`VCS_PRESENT_DEDUP`, `PS2X_PRESENT_REPEAT_MS=8.0`)
- Modificar: `third_party/PS2Recomp/ps2xRuntime/include/runtime/gs/gs_hw.h` (`gsHwLastBatchBlank()`)
- Modificar: `src/rhi/vulkan/rhi_vulkan.cpp` (`PS2X_VK_EARLY_SUBMIT`, pipeline cache em disco `vk_pipelines.bin` com `std::filesystem::path` + header de vendor/device/driverUUID)
- Documentar: `docs/PS2RECOMP_PATCHES.md` (`[gta-recomp]`)

- [ ] **Step 1: Substituir `PS2X_SKIP_DUP_PRESENT` limitado por `VCS_PRESENT_DEDUP` + `PS2X_PRESENT_REPEAT_MS`**
  Diferente do `PS2X_SKIP_DUP_PRESENT` atual do VCS (`ps2_runtime.cpp:3430-3447`, que desliga em `presentMode() == 1` VSync), aplicar `gsHwLastBatchBlank()` + timer de `PS2X_PRESENT_REPEAT_MS` (`8.0` ms) mantendo `VCS_PRESENT_DEDUP=0` como fallback.
- [ ] **Step 2: Cache de pipelines Vulkan + `PS2X_VK_EARLY_SUBMIT`**
  Adaptar `pipelineCachePath()` usando `std::filesystem::path` + `VCS_VK_PIPELINE_CACHE` / `VCS_DATA_DIR/cache/vk_pipelines.bin` (no SA só ativava em Android e concatenava `/` hardcoded), validando `vendorID`, `deviceID` e `pipelineCacheUUID`; submeter o command buffer antes do `vkAcquireNextImageKHR` bloqueante (`PS2X_VK_EARLY_SUBMIT=0` desativa).

---

### Task 2.5: VU1 `@untimed` + `split_balanced` + `worldResidency` Hint

**Arquivos:**
- Modificar: `tools/vu1_recomp.py` (portar `@untimed`, `@untimed_segs`, `untimed_mac_window_wide`, `split_balanced`)
- Criar: `third_party/PS2Recomp/ps2xRuntime/include/runtime/ps2_vu1_untimed.h`
- Criar (se houver programas residuais no survey): `src/game/vcs_hle_untimed.cpp`
- Modificar: `src/game/vcs_hle_world.cpp` & `gs_hw.cpp` (`worldResidency` `0/1/2` + `ReleaseWorldMeshes` para draws VU1 ainda não convertidos para `WorldArena`)

- [ ] **Step 1: Levantar programas VU1 restantes com `PS2X_VU1_STAT=1` / `PS2X_HLE_SURVEY=1`**
  Identificar partículas/efeitos/draws que ainda vão ao VU1 em cutscenes/interiores/fogo/chuva no VCS.
- [ ] **Step 2: Portar `@untimed` e `split_balanced` em `tools/vu1_recomp.py` e `ps2_vu1_untimed.h`**
  Validar 100% com `VCS_UNTIMED_VERIFY=1` contra o interpretador VU1 (0 diffs em pacotes GS + DMEM) + fallback `VCS_UNTIMED=0`.

---

### Task 2.6: `register_split` no `ps2xRecomp` + `PREPEND` no Ninja (`CMakeLists.txt`)

**Arquivos:**
- Modificar: `third_party/PS2Recomp/ps2xRecomp/include/ps2recomp/types.h`, `config_manager.cpp`, `function_table_emitter.{h,cpp}`, `code_generator.{h,cpp}`, `ps2_recompiler.cpp`
- Modificar: `game/vcs/vcs.toml` (`register_split = 8` ou `16`)
- Modificar: `CMakeLists.txt` (`SKIP_UNITY_BUILD_INCLUSION TRUE` via glob `${VCS_GENERATED_DIR}/register_functions*.cpp` cobrindo também `register_functions.cpp`, preservando `CMAKE_CONFIGURE_DEPENDS` da linha 78)
- Modificar: `third_party/PS2Recomp/ps2xRuntime/CMakeLists.txt` (`list(PREPEND RUNNER_SRC_FILES ${PS2X_RUNNER_EXTRA_SOURCES})`)
- Documentar: `docs/PS2RECOMP_PATCHES.md`

- [ ] **Step 1: Implementar `register_split` exatamente como no SA**
  Garantir que `CMakeLists.txt` exclua **todos** os `${VCS_GENERATED_DIR}/register_functions*.cpp` (incluindo o principal) com `SKIP_UNITY_BUILD_INCLUSION TRUE` e mantenha `register_functions.cpp` emitido como stub/despachante para `CMAKE_CONFIGURE_DEPENDS`.
- [ ] **Step 2: Validar com `--recompile` e medir tempo de compilação/link**
  Confirmar tabela completa de funções registrada e `VCS_SELFTEST=1` verde.

---

### Task 2.7: Upscaler Espacial Portátil **FSR 1 (EASU + RCAS)** (`upscale.hlsl` + `upscaler.{h,cpp}`)

**Arquivos:**
- Criar: `src/render/shaders/upscale.hlsl` (EASU 12-tap + RCAS 5-tap em pixel shaders SM 5.0 compatíveis com D3D11, D3D12 e Vulkan; adaptar `#ifdef SA_SPIRV` → `#ifdef VCS_SPIRV`)
- Criar: `src/render/upscaler.h`, `src/render/upscaler.cpp`
- Modificar: `src/render/CMakeLists.txt`, `src/render/gs_shaders.{h,cpp}`, `src/render/presenter.{h,cpp}`
- Auditar RHI: `src/rhi/{rhi.h,d3d12/rhi_d3d12.cpp,d3d11/rhi_d3d11.cpp,vulkan/rhi_vulkan.cpp,null/rhi_null.cpp}` (garantir sampler/render-target pass idênticos nos 3 backends ativos do VCS, com atenção ao D3D12)
- Modificar: `src/settings/` & `src/main.cpp` (`display.upscaler` = `Off / FSR 1`, `display.upscale_sharpness`, `display.render_pct`, interação com `display.scale` / `PS2X_HW_SCALE` de `src/main.cpp:619-633`, env `VCS_UPSCALE`, `VCS_UPSCALE_SHARP`)

- [ ] **Step 1: Registrar `upscale_vs`, `upscale_easu_ps`, `upscale_rcas_ps` em `src/render/CMakeLists.txt`**
  Adaptar `#ifdef SA_SPIRV` → `#ifdef VCS_SPIRV` e seguir convenção de bindings `(b0, t0, s0)` já usada nos outros shaders do VCS.
- [ ] **Step 2: Integrar no `Presenter` apenas quando `src != dst`**
  Definir explicitamente como `display.render_pct` combina/sobrepõe `display.scale` (`PS2X_HW_SCALE`). Quando `upscaler == 0` ou escala >= alvo, manter caminho antigo 100% intacto. Validar em D3D11, D3D12 e Vulkan + `scenes.py compare`.

---

# FRENTE 3 — Estabilidade, Loading Rápido, Guardas de Engine, Áudio/IOP & Completude PS2Recomp

> **Meta:** Reduzir drasticamente telas de loading, eliminar risco de softlocks/NaN em física/câmeras/IOP e elevar a precisão da emulação EE/IOP/SPU2/MemoryCard.

### Task 3.1: Utilitários compartilhados `vcs_hook.h`, `vcs_guest.h` e `src/util/env.h`

- **Criar:** `src/util/env.h` (parser uniforme para switches booleanos/numéricos Regra 1, evitando `std::getenv` ad-hoc com `"00"`/`"false"`), `src/game/vcs_hook.h` (`tryReplace`, `replace`, `callGuest`, `finishGuestCall` sincronizados com `ps2PushCheckpointDefer`/`EeScheduler`), e `src/game/vcs_guest.h` (`inRam`, `inSpan`, `rd8/16/32/f`, `wr16/32/f`, `readCString` parametrizados por `PS2_RAM_MASK`/`PS2_RAM_SIZE`, validando que ponteiros >32 MB do heap estendido só toquem áreas mapeadas além de `PS2_GUEST_RAM_SIZE`).
- **Conformidade com Regra 2 (`DECISIONS.md:76-83`):** Documentar em `vcs_hook.h` que hooks sobre funções recompiladas continuam *before-only* por padrão; qualquer uso de `callGuest` + restauração pós-chamada requer: (a) função alvo comprovadamente folha/sem syscalls bloqueantes ou `DelayThread`, (b) `CheckpointDefer` ativo, (c) checagem explícita `!g_checkpointUnwind && ctx->pc == ra`, e (d) registro/aprovação em `DECISIONS.md`.
- Refatorar gradualmente módulos novos para usar `env.h`/`vcs_hook.h`/`vcs_guest.h` (sem reescrever arquivos antigos desnecessariamente).

### Task 3.2: Aceleração de Loading (`EeScheduler::idleStep` + `vcs_loading.{h,cpp}`)

- **Runtime (unificar mecanismo existente + `docs/PS2RECOMP_PATCHES.md`):** O VCS já possui `ps2PushCheckpointDefer()` / `ps2PopCheckpointDefer()` em `ps2_runtime.cpp:414-429` (cap 65536). Ao portar `EeScheduler::idleStep(bool realTime, uint32_t maxWaitUs)` (`SA/ee_scheduler.h:312`, `EeScheduler.cpp:459-493`) e `deferCheckpoints()`/`resumeCheckpoints()`, **unificar** o defer do VCS no `EeScheduler` (evitando dois mecanismos paralelos de defer com semânticas diferentes e mantendo verificação imediata de `m_stopRequested`).
- **Game:** Identificar no ELF do VCS (`SLUS-21590` via `tools/eedecomp.py` / `VCS_PROFILE`) o loop idle durante leitura de disco/loading screen e a função de barra de progresso do loading screen; criar `src/game/vcs_loading.{h,cpp}` com switches `VCS_IDLE=0` e `VCS_LOADSCREEN=0` (Regra 1) e registrar em `docs/game-internals.md`.
- **Verificação:** Medir tempo de boot até Fort Baxter e de load de save com e sem `vcs_loading`, validando `scenes.py compare` e `saves.py`.

### Task 3.3: Guardas anti-NaN / anti-loop / anti-crash (`vcs_physguard`, `vcs_spawnguard`, `vcs_rwcheck`)

- **Engenharia reversa prévia (`docs/game-internals.md`):** Mapear no VCS os endereços equivalentes a:
  1. `CPhysical::CheckCollision` + pools de veículos/peds/objetos (`vcs_physguard`: zerar `moveSpeed`/`turnSpeed` NaN ou `> kMax`, restaurar matrizes válidas e detectar listas de setores cíclicas — preferindo hooks *before-only* ou função pós-chamada conforme Regra 2, switch `VCS_PHYSGUARD=0`).
  2. `AddPed` / `CWorld::Add` (`0x00347348`) (`vcs_spawnguard`: *before-hook* rejeitando vtable nula/corrompida antes de inserir no mundo, switch `VCS_SPAWNGUARD=0`).
  3. `CStreaming::AddEntity` / `_rwFrameSyncDirty` equivalentes no RSL (`vcs_rwcheck`: proteção contra remoção de `RslObject` em handoff e loops na árvore de frames com `VCS_HD_RADIUS=3`, switch `VCS_RW_GUARD=0`).
- **Verificação:** `tools/soak.py`, `tools/framerate_audit.py --steps 15,30,60,100,144`, e `VCS_HD_RADIUS=3` em rota longa.

### Task 3.4: Guardas temporais de sessão longa (`vcs_timing_scriptcam`, `vcs_timecyc`)

- **Atenção à Regra 2 (`DECISIONS.md:76-83, 1806`):** Em vez de restaurar estado após `g_orig` em função que possa sofrer checkpoint-unwind, verificar primeiro se é possível hookar a função de saída/atualização subsequente ou isolar apenas as chamadas de folha de câmera com aprovação explícita de exceção em `DECISIONS.md` (conforme Task 3.1).
- **`vcs_timing_scriptcam.cpp`:** Rebasear o timer `ms` para `0` ao redor de interpolações de câmera roteirizada para prevenir perda de precisão `float32` após ~4,7 horas (`soak.py`), com fallback `VCS_SCRIPTCAM60=0`.
- **`vcs_timecyc.cpp`:** Se houver cintilação ±1 ULP de iluminação/céu/fog em transições de frame, portar `towardZero` + histerese de `sa_timecyc.cpp` (`VCS_TIMECYC_HYST=0`) de forma segura com Regra 2.

### Task 3.5: IOP RPC Waits, Áudio Pacing/Limiter & MemoryCard JST

- *(Documentar todas as mudanças em `third_party/PS2Recomp/` com `[gta-recomp]` + `docs/PS2RECOMP_PATCHES.md`.)*
- **`ps2xIOP/src/emulator/core/iop_kernel.{h,cpp}` + `iop_emulator.cpp`:** Portar `pumpCallContextWaitUntil()` + argumento `currentCycle` em `WaitSema` / `WaitEventFlag` evitando deadlocks quando threads IOP dormem em RPC aninhado.
- **`ps2_runtime.cpp` (`advanceIopEeCycles`):** Portar `PS2X_IOP_CAP` (`ps2AudioProducedAheadMs() > 30.0`, `PS2X_IOP_CAP=0` desativa).
- **`ps2_audio_out.{h,cpp}`:** Elevar buffers para `120–350 ms` (`max 600 ms`), resampling de excesso até `+2%`, corrigir race de `g_dumpMutex` e adicionar `PS2X_AUDIO_SIM` (`PS2X_AUDIO_REAL=1` override), **preservando integralmente** `ps2AudioAuxOpen/Close/Push` do DualSense.
- **`iop_spu2.{h,cpp}`:** Portar mix 24-bit Core 0 → Core 1 + soft limiter zero-latência a `-1 dBFS` (`PS2X_AUDIO_LIMITER=0` desativa) + métricas estéreo em `PS2X_TRACE_SPU2=1`, **preservando** `setAuxSink`/`setAuxVoices` do VCS.
- **`MemoryCard.cpp`:** Portar `writeMcDateTime` gravando timestamps em JST (UTC+9, `PS2X_MC_TIME_LOCAL=1` reverte). Validar com `tools/build.py --iop-tests`, `tools/soundcheck.py`, `tools/saves.py`.

### Task 3.6: Completude do Emulador (SPR DMAC Chain, `MSKPATH3` EOP, VU1 `MAX/MINI` raw, CFG MAC BFS, `PS2X_VU1_SLICES`, VU0 `VRNEXT` LFSR)

- *(Documentar com `[gta-recomp]` + `docs/PS2RECOMP_PATCHES.md`.)*

- **`ps2_memory.cpp`:** Implementar DMAC chain mode `mode == 1` para `toSPR`/`fromSPR` + split `MSKPATH3` por `EOP` (`PS2X_GIF_PATH3_ORDER=0` desativa).
- **`ps2_vu1_core.cpp`, `ps2_vu1_upper.cpp`, `ps2_vu1_detail.h`, `ps2_vu1_compiled.h`:** Portar `vuMaxBits`/`vuMinBits` (`VCS_VU_MINMAX_RAW=0`), `recomputeProgramMacReads` com BFS de CFG (preservando flags MAC em back-edges de loops), e `finishLongVu1Program` (`PS2X_VU1_SLICES=64`).
- **`ps2xRecomp` (`r5900_decoder.cpp`, `vu_translation_helpers.cpp`):** Portar LFSR hardware 23-bit de `VRNEXT` (`modifiesVFR = true`, escrevendo `ft` via `ps2Vu0RnextWrites()`) na próxima janela de `--recompile`.

---

# FRENTE 4 — Controles, Câmera, Mapa, Pressão Analógica & Captura de Mídia

> **Meta:** Elevar a precisão de mouse/câmera/mira e gatilhos analógicos no VCS, adicionar waypoint por clique no mapa e recursos nativos de Foto/Gravação MP4.

### Task 4.1: Máquina de captura de mouse (`sa_mousecap.h`) + `wheel_decode.h` + `sa_toolkeys`

- **Arquivos:** Criar `src/game/vcs_mousecap.h` (port direto de `sa_mousecap.h`), `src/platform/wheel_decode.h`, e integrar em `src/game/vcs_input.cpp:1545` + `src/platform/platform_sdl3.cpp`.
- **Benefício:** Elimina cliques perdidos ou recaptura acidental pós-Alt-Tab/Escape/Menu, acumula scroll fracionário de trackpads/Shift+Wheel, e opcionalmente oferece `controls.tool_keys` (`Ctrl+Shift+F*`) para liberar F-keys para mods futuros.
- **Testes:** Adicionar caso em `tools/controls_check.py`.

### Task 4.2: Pressão analógica real nos gatilhos (`Pad.cpp` + `vcs_input.cpp`)

- **Arquivos:** `third_party/PS2Recomp/ps2xRuntime/src/lib/Kernel/Stubs/Pad.cpp:231-317` (`[gta-recomp]` + `docs/PS2RECOMP_PATCHES.md`) e `src/game/vcs_input.cpp`.
- **Implementação:** Adotar suporte a `backendData[20] != 0` -> `data[8..19]` em `Pad.cpp` (como SA) **e completar a ponta que faltava no SA**: fazer `vcs_input.cpp` escrever a intensidade analógica `0..255` de `AXIS_LEFT_TRIGGER` / `AXIS_RIGHT_TRIGGER` nos bytes de pressão correspondentes (`Cross`/`Square` quando `pad.trigger_drive` estiver ativo, ou `L2`/`R2`), com switch `VCS_PAD_PRESSURE=0`.
- **Validação:** `tools/controls_check.py` verificando valores intermediários (`~128`) em `padData[14]`/`[15]` com meia pressão de gatilho.

### Task 4.3: Refinamentos de Câmera, Mira & Clique no Mapa

- **Mouse & Câmera (`vcs_input.cpp`, `vcs_footcam.cpp`, `vcs_carcam.cpp`, `vcs_aim.cpp`):**
  - `VCS_MOUSE_SMOOTH` (`MouseSmooth` exponencial para pans lentos em >100 Hz).
  - `VCS_CAM_COLAIM` (testar colisão de câmera ao longo da direção desejada antes do pull-in, parando o "respiro" perto de paredes).
  - `controls.aim_mode` (**Hold** vs **Toggle**) e `controls.steady_camera` (reduz enjoo desligando swing/roll/FOV dinâmico/idle cam).
  - `CARAIM` / `CARAIM2`: preservar heading entre câmera de veículo e modos de mira veicular (*Jive Drive* / turret).
- **Mapa de Pausa (`src/game/vcs_frontend.cpp:60-66, 763-819`):**
  - Adicionar `kSquare = 0x8000` em `vcs_frontend.cpp:60-66` (já usado em `vcs_input.cpp:43`; `game-internals.md:1846` confirma que Square alterna o marcador no mapa do VCS).
  - No ramo `focusClass == kMap`, detectar clique curto esquerdo sem arraste (`|dx|+|dy| < 4 px` no release), converter o deslocamento do clique na tela para o cursor/câmera do mapa (`map + 0xE4 / +0xE8`), aplicar o clamp `reach = rdf(map + 0xF0) - rdf(map + 0x104)` ao redor de `(240, 114)` e pulsar `kSquare` (validando em `tools/menu_check.py` se reposicionamento exige 1 ou 2 pulsos, atrás de `VCS_MAP_CLICK=0`).
- **Barra de Vida na Mira (`vcs_aimbar.cpp` + `vcs_overlaysync.h`):**
  - Exibir barra de vida/colete flutuante sobre o ped sob o retículo durante free-aim (`VCS_AIM_HEALTHBAR=0` desativa).

### Task 4.4: Modo Foto PNG (`vcs_photo.{h,cpp}`) & Gravação Nativa MP4 (`vcs_record.{h,cpp}`)

- **`vcs_photo`:** Interceptar o disparo da câmera fotográfica no VCS e salvar PNG de resolução nativa em `VCS_DATA_DIR/photos/` (`VCS_PHOTO_SAVE=0` desativa).
- **`vcs_record`:** Portar `sa_record.{h,cpp}` + `sa_record_encoder.h` + `sa_record_ffmpeg.cpp`, incluindo toda a infraestrutura de suporte ausente no VCS:
  - `src/rhi/rhi.h` (`class rhi::Readback`, `Device::readTextureAsync(...)`), `src/rhi/rhi.cpp` (fallback síncrono) e implementações assíncronas nos backends, incluindo **implementação própria para `src/rhi/d3d12/rhi_d3d12.cpp`** (inexistente no SA) + `d3d11` + `vulkan`.
  - `src/render/presenter.{h,cpp}` (`present::grab(...)` e ocultação do HUD do gravador antes do grab).
  - `third_party/PS2Recomp/ps2xRuntime/include/runtime/ps2_audio_out.h` & `ps2_audio_out.cpp` (`ps2AudioSetTap(...)` + anel lock-free de 48 kHz; `[gta-recomp]` + `PS2RECOMP_PATCHES.md`) para gravar `.mp4` (H.264 + AAC via `ffmpeg`).

---

# FRENTE 5 — Ecossistema de Mods, Lua 5.4, Modelo PC no Host & Saves PS2

> **Meta:** Elevar o mod loader do VCS ao nível do SA, destravando criação/port de mods via **Lua 5.4**, instalação drag-and-drop de arquivos compactados, renders PC sem quantização 128px e importação/exportação de saves PS2.

### Task 5.1: Instalador Universal C++ (`.zip`/`.7z`/`.rar`) & Caixa de Entrada (`mod_install`)

- **Arquivos:** Portar `src/game/sa_mod_install.{h,cpp}`, `src/game/sa_mod_external.h`, `src/util/zip.h` para `src/mods/vcs_mod_install.{h,cpp}` + conectar em `src/mods/modloader.cpp` (`SDL_EVENT_DROP_FILE` / inbox `modloader/_install/`) e `launcher/model/mods_native.{h,cpp}`.
- **Segurança:** Validação contra zip-slip (`..`), symlinks, executáveis nativos, `mods/.staging` atômico, remoção de pastas wrapper (`modloader/`, pasta única raiz), split automático de pacotes multi-mod, e fallback sem shell para `7z`/`unar`/`bsdtar`.

### Task 5.2: Motor de Scripts **Lua 5.4** + Ponte SCM `vcs_script` + `modsettings`

- **Dependência:** Integrar `third_party/lua` (Lua 5.4, MIT) em `CMakeLists.txt` / `tools/deps.py`.
- **Ponte VCS (`src/game/vcs_script.{h,cpp}`):** Usar a arquitetura de execução de opcodes SCM já mapeada em `src/debug/rig.cpp` e `src/game/vcs_trainer.cpp` (ou chamada direta a `CRunningScript::ProcessOneCommand` do VCS sobre thread scratch no stack, com retorno de condição e saída).
- **Runtime Lua (`src/game/vcs_lua.{h,cpp}`, `vcs_lua_hud_model.h`, `vcs_lua_hud.cpp`):**
  - Sandbox por mod (`64 MB` RAM cap, watchdog `250 ms`, sem `io`/`os` irrestritos, `fs` restrito a `save/` do mod).
  - API: `player`, `world`, `vehicle`, `ped`, `camera`, `clock`, `weather`, `events`, `keys`, `pad`, `hud.toast|text|rect`, `ui.menu`, `game.native(opcode, ...)`, `settings`.
  - **Hot-reload automático** quando um `.lua` é salvo + limpeza automática de entidades criadas ao parar/recarregar o script.
- **Per-Mod Settings (`vcs_modsettings.{h,cpp}`):** Parsear `[settings]` em `mod.ini`, `settings.json` ou `settings.register{}` em Lua, gerando automaticamente página nativa no menu para qualquer mod e atualizando `settings.ini` ou o `.ini` do próprio mod preservando comentários.

### Task 5.3: Evolução do Suporte a Modelos PC (`rwconv` Fixes → `vcs_moddraw` Híbrido no Host)

- **Fase A — Curto prazo em `src/mods/rwconv.cpp` (sem mudar arquitetura):**
  - Corrigir tratamento de materiais com cor terciária/quaternária (`0,255,255` e `255,0,255`) para vidros/pneus; limitar brilho de env-map.
  - Adicionar `damagedAtOk` (reposicionar partes `_dam` de mods VC/SA deslocadas para o centro local de `_ok`) e match por dobradiça mais próxima (`bonet_ok` / typos comuns).
  - Implementar Step 4 da issue `#15`: injetar `wheels.dff`/`.txd` de mods VC substituindo os modelos residentes 320–329 na arena extra (`VCS_WHEELS_MOD=0` fallback).
- **Fase B — Médio prazo: Renderizador Híbrido PC no Host (`vcs_moddraw` + `vcs_carlogic` + `vcs_pedpose` + `vcs_paintjobs` + `vcs_vehfeat`):**
  - *(Nota arquitetural: diferente do `sa_moddraw.h` do SA, que usa `ps2_chain_observer.h`, o VCS não possui `ps2_chain_observer.h` — a integração será nativa via `vcs_rsl_render_native.cpp` + `GSNativeDraw::VcsLit` em `vcs_hle_world.cpp`.)* Desenhar `.dff`/`.txd` PC em **resolução cheia** (DXT/RGBA8 sem reduzir para 128x128 4/8-bit XTX e sem inflar o heap PS2), mantendo o modelo `.mdl` do disco (ou pivôs/colisão ajustados via `vcs_carlogic`) como portador lógico.
  - Destrava: skins de peds PC (`sa_pedpose`), objetos de mapa, paintjobs (`sa_paintjobs`), faróis/setas/volante giratório ImVehFt (`sa_vehfeat`), e torna obsoleta a geração de atlas XTX (`#75`).
- **Verificação:** `tools/carmod_verify.py`, `tools/carmod_check.py`, `tools/weaponmod_check.py`, `tools/rwconv_check.py`.

### Task 5.4: Substituições por Nome, Merges de Dados/Textos & Mods de Áudio

- **`vcs_texmod.{h,cpp}`:** Indexar hashes das texturas `.xtx` do disco para permitir substituição direta por nome (`admiral.txd/body.png` ou solto) sem exigir nomes hash do PCSX2 (`VCS_TEXMOD=0` desativa).
- **`vcs_textmod.{h,cpp}`:** Mapear antes o endereço da função `CText::Get` no VCS (conforme padrão `FUN_003afd78` em `vcs_prompts.cpp`; atenção que `*(0x0048A2A0)` em `game-internals.md:3532` é o **ponteiro da tabela GXT** `{entries, count, data, size}`, não a função!) e interceptá-la para mesclar `.fxt` e `.gxt` PC por chave em runtime sobre o idioma ativo (`VCS_TEXTMOD=0` desativa; documentar endereço em `docs/game-internals.md`).
- **`vcs_mods_merge.{h,cpp}` + `vcs_mod_datafiles.{h,cpp}`:** Merge linha-a-linha por chave para `handling.cfg`, `weapon.dat`, `carcols.dat`, `pedstats.dat`, `timecyc.dat` (com validação estrita de colunas).
- **`vcs_sfxmod.{h,cpp}`:** Interceptar key-on de vozes SFX no pipeline nativo `src/game/vcs_sound.cpp` / `src/sound/libsd.cpp` (`PS2X_IOP=0`, caminho padrão do VCS) para tocar `.wav`/`.ogg`/`.mp3` de mods mantendo pitch/envelope/loop e cap RMS (`VCS_SFXMOD=0` desativa); definir explicitamente na Task se também espelha em `iop_spu2` quando `PS2X_IOP=1`.

### Task 5.5: Live Model Eviction (`#68`) + `vcs_imgmove`

- Completar o backlog `#68` em `src/game/vcs_stream.cpp`: remoção segura (fade + eviction quando refcount == 0, nunca tocando entidades de missão) de veículos/peds/armas ativos ao alternar mods em runtime, e ajuste dinâmico de tabela de streaming (`sa_imgmove`) quando um mod cresce além do tamanho original pós-boot.

### Task 5.6: Saves PS2 (`.psu`, `.max`, `.ps2`) & Perfis de Settings / Mods

- **Saves (`launcher/model/saves_formats.{h,cpp}`, `saves_native.{h,cpp}`):** Portar parser/writer de `.psu`, decoder LZARI `.max`, leitor/gravador de imagem 8 MB `.ps2` (compatível com PCSX2) e integração com `.ps2x-order` + `tools/backup.py`, adaptados ao formato real do VCS em `docs/game-internals.md:3031-3059`: pasta `BASLUS-21590GTA40001/`, `icon.sys` (`964` B), `vcsicon.ico`, arquivo de dados `BASLUS-21590GTA40001` (`179.350` B) e slots `"<slot> <mission name>"` (`98.304` B, magic `"SIMP"` — **não existem `.b` no VCS**), gravando `.ps2x-order` estritamente na ordem `icon.sys`, `vcsicon.ico`, `BASLUS-21590GTA40001`, e depois os slots (pois `FUN_00276bf0` pula as entradas `0..4`).
- **Settings Profiles & Upgrade Seguro (`src/settings/profiles.{h,cpp}`, `settings.h`):** Adicionar `legacyDefault`, `migratedVersion` e perfis nomeados (`vcs_profiles`) com export/import JSON sem caminhos pessoais.
- **Mod Manager UX & Menu Global (`#48`–`#53`):** Portar `sa_modmgr_{verdict,detail,group,view}` + `sa_modprofiles` (`mods_meta.json` + snapshots) e `ui::menufit` + `ui::helpcard` + `sa_keymap_view` diretamente para a base compartilhada do Menu Global 2.0.0.

---

# FRENTE 6 — Launcher, Plataforma, Diagnósticos & Automação de QA

> **Meta:** Fechar pendências do Launcher (Linux/i18n/offline/logs), blindar captura de bugs de usuários (com privacidade) e elevar a cobertura de testes automatizados.

### Task 6.1: Diagnósticos Blindados (`vcs_diag`, F9 Bugshot, `scrub`/`bundle`, `device_info`)

- **Arquivos:** Portar `src/debug/{scrub,bundle,device_info}.{h,cpp}`, criar `src/game/vcs_diag.{h,cpp}` e `src/game/vcs_bugshot.{h,cpp}` (integrando com `src/debug/game_info.cpp`), atualizar `tools/report.py` e **criar `tools/bugreport.py`** (ou consolidar em `tools/report.py`, pois atualmente só existe `tools/report.py` no VCS).
- **Capacidades:**
  - Log assíncrono deduplicado com rate-limit (`logs/game-*.log`, cap 8 MB).
  - **F9 Bugshot:** anel contínuo de frames pré/pós evento + `state.txt` + timeline de presents.
  - **Watchdog de freeze de 8s** monitorando `presentedFrames()` / progresso real da `GameThread` (captura deadlocks mesmo quando o swapchain repete o último quadro).
  - **Scrubbing obrigatório** (remove username, home dir, caminho da ISO) verificado byte-a-byte entre C++ e Python.
  - Tabela de saúde de plugins com auto-desligamento (`VCS_HEALTH_LIMIT`) e Safe Mode no boot após crash.

### Task 6.2: Hardening da Camada de Plataforma (`src/platform/`)

- Portar `quitWatchdog()` (força saída em 3s se shutdown travar), `env_file.{h,cpp}` (`env.txt` antes do primeiro `getenv`), e corrigir `waitNextFrame()` apenas onde seguro mantendo o retorno `bool` de `g_atLead()` (`platform_sdl3.cpp:762`) e todas as APIs DualSense/Aux.

### Task 6.3: Launcher — Fechar Gaps Linux, `i18n`, `tasklog` & Setup Offline

- **Preservar exclusivos do VCS:** `ImageAtlas`, `gamemenu.cpp` (estilo Vice City), `scskiller.cpp`, `sound.cpp` (SFX), `addToSteam()`.
- **Portar do SA:**
  - `system_linux.cpp`: `copyText` via `wl-copy`/`xclip`/`xsel` e `systemLanguage()`, fechando os itens abertos de `docs/LAUNCHER.md`.
  - `launcher/core/i18n.{h,cpp}` + `launcher/lang/*.lang` + `tools/i18n.py` (substituir `App::isPt()` mantendo PT-BR + EN e permitindo novas traduções).
  - `launcher/model/tasklog.{h,cpp}` + `screens/report.cpp` interativo + `offline_manifest.json` + `tools/gen_offline_setup.py` + `ui::State::relayout` + `--hits` hit-testing.

### Task 6.4: Toolchain (`game_inputs_hash`, `shaderc.py`, `deps.py` SHA-256)

- Portar `game_inputs_hash()` para `tools/toolchain.py` e `not_game_changes()` para `tools/doctor.py` (evitando "Update build" falso quando só docs/launcher mudam) — **mantendo o fallback `curl.exe` Schannel** do VCS.
- Portar `tools/shaderc.py` (`--check --compare` rodando `spirv-val` + `D3DCompile` sobre `src/render/CMakeLists.txt`).
- Adicionar verificação `sha256` em `tools/deps.py` para todas as dependências baixadas.

### Task 6.5: Suíte de QA (`slots.py`, `backend_parity.py`, `ab_runtime.py`, `ui_audit.py`, `env_switch_check.py`, `tests/`)

- Portar `tools/slots.py` (evita corrida entre testes concorrentes) para `tools/gamectl.py` / `tools/rig.py`.
- Portar `tools/backend_parity.py` (comparação automatizada D3D11 vs D3D12 vs Vulkan com máscara de movimento), `tools/ab_runtime.py` (ABBA anti-ruído), `tools/ui_audit.py`, `tools/env_switch_check.py` / `tools/check_platform_rules.py` e `tools/menu_deadend_check.py`.
- Criar diretório `tests/` no VCS, permitir `PS2X_BUILD_TEST` (hoje forçado `OFF` em `CMakeLists.txt:18`) via opção de CMake, e adicionar em `third_party/PS2Recomp/ps2xTest` os testes ausentes (`ps2_float_semantics_tests.cpp` para `+-max`, `SetupThread`, `PEXEW`, `MSKPATH3`, `SPR chain`, `register_split`).

---

## Checklist de Verificação por Frente (Critério de Aceite)

Para **toda** entrega de Task/Frente:
1. Build ThinLTO sem erros nem warnings novos: `python tools/build.py --opt lto`
2. Self-test + RHI debug limpo: `VCS_SELFTEST=1 PS2X_RHI_DEBUG=1` em D3D12 e Vulkan (`0 failure(s)`)
3. Paridade visual & gameplay: `python tools/scenes.py capture build/scenes/new --hidden; python tools/scenes.py compare build/scenes/reference build/scenes/new`, `tools/cutscene_check.py`, `tools/hdworld_missions.py` (`result.json` com `passed: true`), `tools/controls_check.py`, `tools/menu_check.py`, `tools/saves.py`
4. Verificação de regressão de performance: `tools/bench.py` / `tools/bench_avenue.py` / `tools/cruise.py`
5. Auditoria formal aprovada pelo **Agente Auditor** (`git diff` revisado + switches Regra 1 + logs anexados) e atualização de `docs/PS2RECOMP_PATCHES.md`, `docs/game-internals.md` e `docs/PERFORMANCE.md` quando aplicável.
