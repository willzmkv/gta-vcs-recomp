# Handoff — Investigação de Regressões Visuais (pós-Etapa 1.1 / 1.2 até HEAD)

Atualizado em: `2026-11-30 15:00 (-03:00)`.
Este documento registra o estado exato da árvore, o que foi medido/observado diretamente na investigação visual e os próximos passos prioritários para o próximo agente continuar sem retrabalho.

---

## 1. Onde tudo está

- **Repositório / worktree:** `D:\Games\vcs-agent` (branch `exp/native-cxx`, `HEAD` = `1a44db1`).
- **Alterações não commitadas na working tree:** **31 arquivos modificados** (vindos das rodadas anteriores de pacing/GameThread, especialização de shaders, Hi-Z/Indirect e cache lazy no `gs_hw.cpp` — **esta sessão não editou código-fonte nem recompilou `vcs.exe`**; apenas criou scripts de diagnóstico e capturas).
  - Lista (`git status --short`):
    - `docs/`: `NATIVE_CXX_REWRITE.md`, `PERFORMANCE.md`, `PS2RECOMP_PATCHES.md`, `game-internals.md`
    - `src/debug/selftest.cpp`
    - `src/game/`: `vcs_anim.cpp`, `vcs_collision_native.{cpp,h}`, `vcs_hle_world.{cpp,h}`, `vcs_overrides.cpp`, `vcs_rsl_render_native.cpp`, `vcs_rsl_world.cpp`, `vcs_vu0_native.cpp`, `vcs_world_hd.cpp`
    - `src/platform/`: `platform.h`, `platform_sdl3.cpp`
    - `src/render/`: `CMakeLists.txt`, `gs_shaders.{cpp,h}`, `world_gpu_types.h`, `shaders/{gpu_cull,gs_draw,hiz_downsample}.hlsl`
    - `src/rhi/d3d12/rhi_d3d12.cpp`
    - `third_party/PS2Recomp/ps2xRuntime/`: `include/runtime/gs/gs_hw.h`, `include/runtime/ps2_present.h`, `include/runtime/ps2_render_worker.h`, `src/lib/gs/gs_hw.cpp`, `src/lib/ps2_render_worker.cpp`, `src/lib/ps2_runtime.cpp`
- **Binário atual:** `D:\Games\vcs-agent-build\vcs.exe` (`build_info.json`: commit `1a44db173a83bab6120b53345fcf02ea0c54ecb8`, `optimised: ThinLTO`, compilado em `2026-11-30 02:38`).
- **Configuração ativa do usuário (`D:\Games\vcs-agent-build\vcs.ini`):**
  - `display.renderer=1` (`rhi::Backend::Vulkan` em `src/rhi/rhi.h:282-288`: `0=D3D11, 1=Vulkan, 2=Null, 3=D3D12`)
  - `display.window=1`, `display.aspect=0`, `display.hud=2`, `display.scale=0`, `display.msaa=1`, `display.aniso=16`, `display.fps=100`, `display.timing=1`, `display.vsync=2`
  - `world.view_distance=100`, `world.hd_radius=3`, `world.fps_target=0`, `world.vehicle_density=100`, `world.pedestrian_density=100`, `world.distant_traffic=100`, `world.distant_crowds=100`, `world.population_distance=100`, `world.detail_distance=100`
  - `graphics.post_process=1`, `graphics.exposure=100`, `graphics.rain_droplets=1`, `graphics.stochastic=1`, `graphics.texture_replacements=1`, `graphics.perf_overlay=1`
  - `mods.enabled=1` (`HD Hands`, `HD Hud` em `D:\Games\vcs-agent-build\modloader`, 160 PNGs de HUD indexados; sem pacote de texturas de mundo em `D:\Games\vcs-agent-build\textures`).
- **Saves do usuário identificados:**
  - `D:\Games\vcs-agent\build\rig\saves\user\mc0\BASLUS-21590GTA40001\1 Cholo Vitorioso`
  - `C:\Users\dejot\AppData\Local\VCSRecomp\mc0\BASLUS-21590GTA40001` (`1 Medo de Neg%F3ciar`, `2 Soldado`, pasta viva usada quando `VCS_DATA_DIR` não é sobrescrito, com `cache\SLUS_215.90`).
- **Vídeo de referência do usuário:** `C:\Users\dejot\Videos\2026-11-29 15-27-35.mp4` (`23:46` -> `01:26`, saindo de `pos=-815.47 -1185.79 10.94` em moto Sanchez rumo a Little Havana / Downtown).

---

## 2. Sintomas relatados pelo usuário

O usuário relatou perda acentuada de fidelidade gráfica acumulada desde **Etapa 1.1 e 1.2** (`f3f624d`) até o estado atual:
1. **Cintilação constante entre elementos 3D** como se fossem descarregados e recarregados continuamente.
2. **Portas não aparecendo / ficando transparentes**.
3. **Árvores cintilando**.
4. **Chão ficando com blocos sem textura**.
5. **Coronas perderam o glow colorido clássico e ficaram praticamente opacas**.
6. **Mundo perdeu vividez e o efeito de `trails` parece completamente desligado**.

*(Observação sobre por que o gate anterior `scenes.py compare` reportou `8/8 ok`: ele comparou contra `D:\Games\vcs-agent-build\run\m3_scenes_ref`, que já tinha sido capturado após o M3 em `2026-11-29`, não contra uma referência limpa pré-Etapa 1.1.)*

---

## 3. Bug já comprovado em log/código (`vcs_rsl_render_native.cpp`)

- Arquivo: `D:\Games\vcs-agent\src\game\vcs_rsl_render_native.cpp`, função `stripRenderImpl` (linhas `1971-2038`, modificação não commitada desde `1a44db1`).
- **Problema:** foram adicionados dois `return true;` precoces sem executar a restauração final de estado (linhas `2035-2037`):
  - Linha `1985-1986`: `if (rd32(rdram, kForceShadowPass) != 0u) return true;`
  - Linha `2010-2011`: `if (!anyAlpha) return true;`
  - Código original sempre executava ao final de `stripRenderImpl`:
    ```cpp
    setAlphaTestBit(rdram, 1u);
    resetLights(rdram);
    return invokeUvSetHook(rdram, ctx, runtime, kEnvStateBase, 1.0f, 1.0f, 0x0039EBE4u);
    ```
  - Ao pular essas três chamadas quando não há strips alpha (ou em `kForceShadowPass != 0`), o código deixa luzes sujas, a matriz de envmap/UV sem reset `(1.0f, 1.0f)` e `alphaTestBit = 0` se o último strip opaco teve `raster == 0`.
- **Evidência em log (`D:\Games\vcs-agent-build\run\w6_ver_rslren.log`, `VCS_NATIVE_RSL_RENDER_VERIFY=1` isolado):**
  - `checked=2883584 diffs=760 fallbacks=429` (`0` diffs até `1310720`, depois `760` diffs a partir de `DIFF #1 fn=0x003C3E58 obj=0x0149AD70 cur=(848 vs 784) dirty=(0x10 vs 0x10) pktSame=0`, incluindo também `fn=0x0039EC18` em `DIFF #9/#10`).
  - Investigar também `DIFF #9/#10` (`fn=0x0039EC18`) após corrigir `stripRenderImpl` para zerar todos os diffs do modo verify.

---

## 4. Suspeitos levantados por inspeção de código (ainda exigem isolamento A/B)

### A. Mudanças não commitadas (`1a44db1..working tree`)
1. `third_party/PS2Recomp/ps2xRuntime/src/lib/gs/gs_hw.cpp` + `src/render/shaders/hiz_downsample.hlsl` + `src/rhi/d3d12/rhi_d3d12.cpp`:
   - `buildHiZPyramid` passou a usar `halfHiZ` (`PS2X_HIZ_HALF=0` desativa), `cs_hiz_tail` (`u8..u11` em 1 dispatch) e removeu `m_dev.uavBarrier(nullptr, m_hizTex.get())` após mip0 e cada downsample mip (`gs_hw.cpp:4088-4147`), além de remover `flushBarriers()` imediato dentro de `D3D12::uavBarrier()`.
   - Verificar especialmente em **Vulkan** e **D3D12** se há hazard/corrupção no Hi-Z (causando culling/cintilação de chunks/portas/árvores) ou nas transições de sub-recursos em `rhi_vulkan.cpp` (`barrierMip` / `cs_hiz_tail`).
   - `PS2X_HW_ARENA_SPECIALISE=1` (`gs_draw.hlsl` `ps_world_arena` em 8 variantes `SAMPLE_MODE=0..7`, `PS2X_HW_ARENA_SPECIALISE=0` desativa) e subida para 16 buckets indirect + `PS2X_HW_INDIRECT_MIN=32`.
   - Otimizações de `GsStage`: `m_rtPageMask` (512 bits), `m_pageWriteSeq` (`pagesUntouched` substituindo vetor `gens`), `m_dbpLastPending` (`PS2X_HW_LAZY_DBP=0` desativa), `m_cpuTransferDirty`, `m_mergeRing` (tabela plana substituindo `std::unordered_set<uint64_t> m_mergeParticipants` — atenção a `kMergeRingSize=131072`, limpeza aos 65536 e colisões/evicção vs `m_meshLru`), `m_texTouchMemo` (`touchTextureLru`) e `m_blockUploads` dead-tail reuse.
     - **Atenção para "blocos sem textura":** conferir se `pagesUntouched` (`m_pageWriteSeq`) pode marcar erroneamente um upload/textura como intacto quando páginas foram alteradas por outro caminho (`m_pageGen` só incrementa em `touchTransferDestRange`, mas verificar `UploadImage`, `overlapsRenderTarget`, `m_rtPageMask`, `evictTextures()`, `trimBindlessPool()`).

### B. Commits desde Etapa 1.1/1.2 (`f3f624d .. 1a44db1`)
1. `1ba5c34` (`Little Havana: packet buffer 2x2MB, dynamic draw distance, lazy mesh cache e recorte alfa das palmeiras`):
   - `src/render/shaders/gs_draw.hlsl:481/631` + `gs_hw.cpp:3507/3776` (`PS2X_HW_CUTOUT_TWOPASS`, `PS2X_HW_ALPHA_FIX`): divide draws com `fge && ate && (atst==5||6) && afail==0 && aref<112 && zwrite && abe && ba==0 && bb==1 && bd==1 && texMinAlpha<96` em 2 passes com `filterDest.z = minA`. Confirmado impacto visual nas palmeiras em `vis_repro` (`havana_sunset_diff6x.png`). Checar se esse filtro afeta portas transparentes, cercas, árvores ou coronas com `abe`!
   - `gs_hw.cpp` `HasCachedMesh` / `PS2X_HW_LAZY_MESH` / `PS2X_HW_MERGE_PRUNE` / `m_meshSeen`: checar descarte de vértices em cache vs `evictMeshes` / `ArenaMesh`.
   - `src/game/vcs_distance.cpp` (`VCS_DYN_DIST`, `g_hdCap` mudando dinamicamente HD radius / detail / propFloor).
2. `4a23347 .. 941513b` (M2 WorldArena + Bindless + M3 Reversed-Z Two-Pass Hi-Z + Multi-Draw Indirect):
   - `evictMeshes` vs `m_arenaMeshes`, `trimBindlessPool` / `ensureBindlessSlot` (se `bindlessSlot == 0` ou slot invalidado após eviction -> textura incorreta/faltando), `cs_cull_pass1` / `cs_cull_pass2` / `cs_update_vis` (rejeição ou piscada de porta/árvore/objeto ao mover câmera).
3. `f3f624d .. d2b9cc1` (Passos 1.1, 1.2, 2.1, 2.2):
   - `vcs_renderer_native.cpp` (`renderSortedFadeListImpl`, `shouldDrawFadeEntityCommon`, `renderEverythingBarRoads`, culling de setores/entidades, alpha fade de portas/árvores).

---

## 5. Experimentos visuais já rodados nesta sessão e limitações encontradas

Scripts salvos (não tracked) em `C:\Users\dejot\.gemini\antigravity-cli\brain\dc32b6eb-e4b2-41d2-b520-d3d29e12c351\scratch\`:
1. `vis_bisect.py` -> saída em `D:\Games\vcs-agent-build\run\vis_bisect\` (`cur_default` vs `ref_pure`):
   - Save `fortbaxter`, `PS2X_CAPTURE_SIZE=1280x720`, mas `toolchain.test_window()` fixou `30 fps` e swapchain `640x448`. `havana_day_0.png` deu diff médio `0.39` (não reproduziu os bugs relatados).
2. `vis_repro.py` -> saída em `D:\Games\vcs-agent-build\run\vis_repro\` (`cur` vs `pure_pre`):
   - Save `saves/user` (`1 Cholo Vitorioso`), `VCS_TIMING=1`, `VCS_FPS=100`, `VCS_RHI=vulkan`, `PS2X_CAPTURE_SIZE=1920x1080` (swapchain ainda ficou `640x448` porque `VCS_FULLSCREEN=0`).
   - `havana_sunset_0.png` estático teve `diff=2.74`; imagem `havana_sunset_diff6x.png` + recortes `{cur,pure_pre}_palms_crop.png` mostram diferença clara nas bordas das palmeiras (`PS2X_HW_ALPHA_FIX` / `PS2X_HW_CUTOUT_TWOPASS`).
   - Em `vr_cur.log`, `evicts 0`, `cached 7354` (não atingiu pressão de despejo de malhas/texturas nem `trimBindlessPool`).
3. `vis_4k.py` -> saída em `D:\Games\vcs-agent-build\run\vis_4k\` (`cur_vk`, `cur_d3d12`, `pure_pre_vk`):
   - Save `saves/user`, `VCS_FULLSCREEN=1` (`Vulkan swapchain 3840x2160` observado em `v4k_cur_vk.log`), `VCS_TIMING=1`, `VCS_FPS=100`, `PS2X_CAPTURE_SIZE=1920x810`.
   - Em `havana_day_0.png` e `safehouse_night_0.png` desse script curto, portas, bloom/trails (`[gs-hw] motion blur: 508 blends, 491 from the history (7 pictures kept), ghost 35.1 ms behind`), coronas e chão ainda apareceram normais — **portanto os scripts curtos ainda NÃO reproduziram as condições exatas em que o usuário vê as 4 regressões**.
   - Ambos `v4k_cur_vk.log` e `v4k_cur_d3d12.log` registraram 1 run isolado `[frames] black run of 1 host frames from 2413 (luma before 116.2, after 102.2)`.

---

## 6. Plano imediato para o próximo agente

1. **Corrigir primeiro o bug já confirmado de verify:**
   - Em `D:\Games\vcs-agent\src\game\vcs_rsl_render_native.cpp` (`stripRenderImpl`, linhas `1985` e `2010`), garantir que `setAlphaTestBit(rdram, 1u); resetLights(rdram); return invokeUvSetHook(... 1.0f, 1.0f ...);` execute sempre ao final (ou reverter os early returns para um fluxo único), compilar e validar `VCS_NATIVE_RSL_RENDER_VERIFY=1` = `0 diffs`.
2. **Reproduzir fielmente o ambiente/cenário do usuário antes de sair otimizando:**
   - Testar usando cópia de `C:\Users\dejot\AppData\Local\VCSRecomp\mc0` (`1 Medo de Neg%F3ciar`, incluindo verificar o estado em RAM da opção de **Trails** `0x48653C` / menu do save!) e também rodando rota longa real (`D:\Games\vcs-agent\tools\routes\havana_downtown.txt` + loop contínuo em 3840x1620 / `display.aspect=0`, Vulkan e D3D12) tempo suficiente para forçar streaming/despejo de `m_meshLru`, `m_texLru`, `WorldArena` e `bindless` (`> 85%` de capacidade).
   - Se os sintomas ocorrerem apenas em áreas/portas específicas (ex.: interiores/barracas/lojas/impérios/Fort Baxter) ou em build real sem `rig` (`VCS_DATA_DIR`), capturar sequência multi-frame em movimento com `rig`/`screenshot` (ou pedir ao usuário coordenadas exatas/`F3`/overlay se algum caso continuar não reproduzível).
   - Comparar visualmente (por imagens lidas diretamente com `read_file`) o estado atual contra um build limpo em `3f9cc36` (antes de `Passo 1.1 & 1.2`) ou desligando em grupos:
     1) não-commitados (`PS2X_HW_ARENA_SPECIALISE=0`, `PS2X_HIZ_HALF=0`, `PS2X_HW_INDIRECT_MIN=4`, `PS2X_HW_LAZY_DBP=0`, `PS2X_HW_EARLY_PNG=0`, barreiras Hi-Z, `m_pageWriteSeq`, `m_texTouchMemo`, `m_mergeRing`);
     2) M3/M2 (`PS2X_GPU_CULL=0`, `PS2X_GPU_DRIVEN=0`);
     3) `1ba5c34` (`PS2X_HW_ALPHA_FIX=0`, `PS2X_HW_CUTOUT_TWOPASS=0`, `PS2X_HW_LAZY_MESH=0`, `VCS_DYN_DIST=0`);
     4) Passos 1.1–2.2 (`VCS_NATIVE_RENDERER=0`, `VCS_NATIVE_RSL_RENDER=0`, `VCS_RSL_ITEMS=0`, `VCS_RSL_WORLD=0`, `VCS_HLE_WORLD=0`);
     5) Pós-FX / amostragem (`PS2X_HW_POSTFX=0`, `PS2X_HW_BLUR_HISTORY=0`, `VCS_POST_PROCESS=0`, `VCS_STOCHASTIC=0`, `PS2X_HW_GATHER=0`).
3. **Limpeza e portões finais:**
   - Após corrigir todas as regressões visuais (zero cintilação/desaparecimento de portas/árvores/chão sem textura, coronas com glow/transparência corretos, vividez e trails idênticos ao pré-1.1), validar com `--opt lto`, `VCS_SELFTEST=1 PS2X_RHI_DEBUG=1`, `*_VERIFY=1` relevantes sem regressão (`0 diffs`), comparação visual direta por PNG contra referência pré-1.1/`PS2X_GPU_DRIVEN=0`, remover os diretórios temporários em `D:\Games\vcs-agent-build\run\vis_*` se apropriado e atualizar `D:\Games\vcs-agent\docs`.
