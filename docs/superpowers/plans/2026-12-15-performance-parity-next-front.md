# Plano Técnico de Engenharia: Paridade de Desempenho Nativo (`exp/native-cxx` — Frentes A–F)

**Data:** 2026-12-15  
**Branch alvo:** `exp/native-cxx` (estado base: `c13054c`)  
**Objetivo:** Eliminar o gargalo estrutural de CPU (`GameThread`) e submissão/GPU restante (`RenderWorker`/RHI) para equiparar ou superar ports C++ x64 nativos em DX9+DXVK (referência comparativa: `re3`/`reVC`/`reLCS` C++ + `librw` + DX9/DXVK), preservando integralmente a semântica do código PS2, os switches de fallback (Regra 1 do `AGENTS.md`) e os portões de paridade do repositório.

---

## 1. Diagnóstico Comparativo: Por que o Port Nativo DX9+DXVK Ainda Entrega Mais FPS em Cenários Pesados

A comparação arquitetural com um port C++ x64 nativo (`librw` + `d3d9` via DXVK) mostra **quatro diferenças estruturais** que explicam a vantagem atual em cenários de cidade densa (Little Havana / Downtown):

| Camada | Port C++ Nativo (DX9 + DXVK) | `vcs-agent` Atual (Pós-Frente 2 `a95a72c`, ThinLTO) | Custo Medido em `vcs-agent` |
|---|---|---|---|
| **Execução da lógica de jogo (`GameThread`)** | C++ x64 compilado direto com registradores locais, ponteiros diretos e sem checagem de limite por acesso RAM | **~45.3%** das amostras da `GameThread` ainda executam código MIPS recompilado (`generated/ee/`): checagem `addr < g_ps2FastReadLimit` em cada `READ`/`WRITE`, spills/reloads em `ctx->r[]`/`ctx->f[]` e `eeCheckpointDue()` em back-edges | `game = 8.04–9.61 ms/frame` em `bench_avenue.py` 4K; com **FSR 1 at 67%** (`host = 1.66 ms`), a **`GameThread` é o teto rígido (~91–104 fps)** |
| **Subsistemas ainda em MIPS / sem LOD de simulação** | Física, colisão de setores, `ProcessControl`/`PreRender` e scripts em C++ nativo | Colisão de setores (`FUN_0034FD60` `0.9%` self / `~8.4%` incl.), Script VM (`FUN_002560D8` `0.9%`), `CAutomobile::PreRender` (`0x141FE8`), `CPed::ProcessControl` (`0x1F4BF0`), `CAutomobile::ProcessControl` (`0x13A0A0`), sem time-slicing para `84–105` peds / `65–71` veículos além do raio próximo | Soma vários ms na `GameThread` mesmo com `Crowd Bands = 1` |
| **Submissão & CPU de render (`RenderWorker`)** | VBs/IBs estáticos submetidos via `librw` sem reconstrução de comandos VIF1/VU1 | Após GPU-Driven Milestone 3 (`941513b`), `VcsWorld` caiu para `10–14` chamadas indiretas/frame, mas `prepareArenaBatch` ainda reconstrói `GpuChunkMeta`/`GpuWorldConstants` (`~1.2 MB/frame`), `~1,545` draws `VcsLit`/`VcsSkinned`/`fx` vão 1 a 1 e `skin()` roda em CPU | `gs_ms = 8.0–8.1 ms`, `worker_ms = 6.5–6.8 ms` em `bench.py drive` |
| **Rasterização 4K** | DX9+DXVK rasteriza direto em RHI nativo | Com FSR 1 (`67%`: `2573x1447 -> 3840x2160`), `host_ms` cai de `16.61 ms` (`59.5 fps`) para **`1.66 ms` (`91.0 fps`)** | GPU **não é** o gargalo principal quando FSR está ligado (`GameThread 9.61 ms` vs `host 1.66 ms`) |

**Prioridade absoluta:** atacar primeiro a `GameThread` (**Frentes A → B → C → D**), e em seguida limpar o restante de `RenderWorker`/RHI (**Frente E**) e fechar com PGO (**Frente F**).

---

## 2. Regras Obrigatórias de Execução (Invariantes do Projeto)

Qualquer agente executando este documento **deve** cumprir:

1. **Regra 1 (`AGENTS.md` + `docs/NATIVE_CXX_REWRITE.md`):**
   - Toda otimização estrutural ou substituição nativa **DEVE** manter fallback emulado/anterior funcional via variável de ambiente (`VCS_*=0` ou `PS2X_*=0`).
   - Todo switch novo ou alterado em `src/` precisa estar documentado em `docs/PROGRESS.md` e passar em `python tools/env_switch_check.py --strict`.
2. **Regra 2 (`docs/DECISIONS.md` — Hooks & `CheckpointDefer`):**
   - Nunca invocar código guest recompilado a partir de dentro de um hook sem que seja estritamente antes do corpo original (before-only) ou protegido por exceção documentada + `CheckpointDeferGuard` (`src/game/vcs_hook.h`).
3. **Integridade de Repositório (`AGENTS.md`):**
   - **Nunca commitar** ISO, ELF, `generated/`, `build/`, nem listagens/dumps de decompilação (`build/analysis/`).
   - Nunca rodar testes sobre o memory card do usuário (`%LOCALAPPDATA%/VCSRecomp/mc0`); sempre isolar via `VCS_DATA_DIR` / `tools/rig.py`.
   - Executar testes em modo `--hidden` (`toolchain.test_window`, salvo medição explícita que exija janela).
   - Toda descoberta de structs/endereços entra em `docs/game-internals.md`, patches em `third_party/PS2Recomp/` entram em `docs/PS2RECOMP_PATCHES.md`, e cada passo concluído entra no **Diário Técnico** de `docs/NATIVE_CXX_REWRITE.md`.
4. **Cuidado Windows / libc++ (`AGENTS.md` + `PERFORMANCE.md 29`):**
   - Em caminhos quentes em `llvm-mingw`, evitar `std::chrono::steady_clock::now()`, `std::recursive_mutex` e waits com spin no último ms; usar `ps2x::hostNow` / `waitUntil` / `waitFor` / `RecursiveMutex` de `third_party/PS2Recomp/ps2xRuntime/include/runtime/ps2_host_std.h`.
   - Sempre medir benchmarks com **`python tools/build.py --opt lto`** (ThinLTO), nunca comparar performance em `--quick`.

---

## 3. Frente A — Arena Virtual Direta de Memória Guest (`Passo 3.1`)

**Alvo:** Eliminar a checagem de faixa em cada acesso à memória em `generated/ee/` (`-1.5 a -2.5 ms` estimados na `GameThread`).

### 3.1 Estado Atual Verificado
- Em `third_party/PS2Recomp/ps2xRuntime/include/ps2_runtime_macros.h` (linhas 639–658), todos os acessos gerados `READ8..READ128` e `WRITE8..WRITE128` chamam `ps2Read<T>` / `ps2Write<T>`:
  ```cpp
  if (addr < g_ps2FastReadLimit) [[likely]]
  {
      T value;
      std::memcpy(&value, rdram + addr, sizeof(T));
      return value;
  }
  return ps2ReadChecked<T>(rdram, ctx, runtime, addr, pc);
  ```
- Em `third_party/PS2Recomp/ps2xRuntime/src/lib/ps2_runtime.cpp` (linha 1368), `g_ps2FastReadLimit` e `g_ps2FastWriteLimit` já são expandidos por padrão até `PS2_RAM_SIZE - 16u` (`128 MB - 16`, antes 32 MB em `PS2_FAST_RAM_LIMIT = 0x01FFFFF0u` em `ps2_runtime.h:262`), mas:
  1. **Toda leitura/escrita não-hinted** paga comparação + branch condicional + leitura da variável global `g_ps2FastReadLimit`/`g_ps2FastWriteLimit` (não-constante por causa de `VCS_WATCH`/`VCS_RWATCH` em runtime).
  2. Acessos via espelhos PS2 (`0x20xxxxxx`, `0x30xxxxxx`, `0x80xxxxxx`, `0xA0xxxxxx`), scratchpad (`0x70000000..0x70003FFF`) e registradores I/O (`0x10000000+`) caem no `[[gnu::noinline]] ps2ReadChecked` / `ps2WriteChecked`, acumulando ~`2.2%` do perfil em `ps2ReadChecked<uint32_t>`.
- Em `third_party/PS2Recomp/ps2xRuntime/src/lib/ps2_write_watch.cpp` (linhas 183–220):
  - Windows usa `VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE)`.
  - Linux usa `mmap` + `userfaultfd` (`UFFD_FEATURE_WP_ASYNC`) apenas quando `PS2X_WRITE_WATCH=1`.

### 3.2 Design Proposto
Criar uma reserva de espaço de endereçamento virtual contíguo controlada por `PS2X_DIRECT_ARENA=1` (fallback `PS2X_DIRECT_ARENA=0` mantendo o caminho atual com `g_ps2FastReadLimit`):

1. **Reserva Contígua de 4 GB (ou Janela Alinhada de 512 MB + Tratador de Falha):**
   - **Opção recomendada (menor atrito com `MEM_WRITE_WATCH` no Windows e portável para Linux):**
     - Reservar **4 GB** (`0x100000000ull`) com `VirtualAlloc(nullptr, 4 GiB, MEM_RESERVE, PAGE_NOACCESS)` no Windows (`mmap(nullptr, 4 GiB, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0)` no Linux), **com commit sob demanda apenas nos subintervalos mapeados**.
     - **Atenção crítica ao `MEM_WRITE_WATCH` no Windows:** `VirtualAlloc` **não permite** `MEM_COMMIT | MEM_WRITE_WATCH` sobre uma região reservada sem `MEM_WRITE_WATCH` na chamada `MEM_RESERVE` original!
       - Verificar na implementação: testar se `VirtualAlloc(nullptr, 4 GiB, MEM_RESERVE | MEM_WRITE_WATCH, PAGE_NOACCESS)` funciona no Windows 10/11 sem consumir commit físico pelos 4 GB inteiros (apenas reserva VAD; `MEM_COMMIT` é feito somente em `[0x00000000..PS2_RAM_SIZE)`). Se `MEM_WRITE_WATCH` sobre 4 GB falhar ou inflar tabelas do kernel, alternativa limpa: reservar `[0x00000000..0x10000000)` (`256 MB`) para RDRAM + `PS2X_WRITE_WATCH`, ou usar fallback `MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH` só nos `128 MB` quando `PS2X_WRITE_WATCH` estiver ligado e tratar espelhos/scratchpad/I/O via trap handler.
     - **Sub-regiões mapeadas na arena de 4 GB:**
       - `base + 0x00000000 .. + 0x07FFFFFF` (`128 MB`, `PS2_RAM_SIZE`): `PAGE_READWRITE` / `PROT_READ | PROT_WRITE` (RDRAM principal).
       - `base + 0x70000000 .. + 0x70003FFF` (`16 KB`): **Commit direto do Scratchpad** dentro da mesma arena contígua (`m_scratchpad` passa a apontar para `base + 0x70000000`!). Isso **elimina `ps2ReadChecked` para todo acesso a scratchpad** (desde que `ps2SetScratchpadHostPtr` aponte para esse endereço). Nota: verificar que `PS2Memory` DMA (`toSPR`/`fromSPR` em `ps2_memory.cpp:2240,2323`) continua usando `m_scratchpad` normalmente!
       - **Páginas não comitadas (`PAGE_NOACCESS` / `PROT_NONE`):**
         - `[0x10000000..0x1FFFFF00)` (I/O EE/GS/GIF/VIF/DMAC) → acesso gera `STATUS_ACCESS_VIOLATION` / `SIGSEGV`.
         - Espelhos `0x20/0x30/0x80/0xA0`:
           - No Linux/Windows modernos (`VirtualAlloc2` `MEM_REPLACE_PLACEHOLDER` + `MapViewOfFile3` no Windows 10 1803+; `memfd_create` + `mmap(MAP_FIXED)` no Linux) é possível mapear **alias de páginas físicas idênticas** em `0x00000000`, `0x20000000`, `0x30000000`, `0x80000000`, `0xA0000000` sem custo de falha de página! **Porém**, `MapViewOfFile3` é incompatível com `MEM_WRITE_WATCH` (`ResetWriteWatch`). Portanto, escolher explicitamente uma das duas táticas e documentar a escolha em `docs/DECISIONS.md`:
             - **Tática A (preferida se `WriteWatch` continuar ativo):** `PS2_RAM_SIZE` + Scratchpad (`0x70000000`) comitados na arena (`MEM_RESERVE | MEM_WRITE_WATCH` se suportado em 4 GB, ou máscara `uint32_t eff = addr;` sem `if (addr < limit)` com trap em páginas `PAGE_NOACCESS` para I/O e espelhos). Como acessos a espelhos em código recompilado são raros (e no `SEH/VEH` podem ser resolvidos em software ou via remapeamento só se espelhos não forem quentes), medir quantos traps/frame ocorrem com um contador de telemetria! Se espelhos forem frequentes no código gerado, **mascarar no ponto de leitura ou resolver no codegen** antes de depender de trap!
             - **Tática B:** Em acessos de RDRAM quando `PS2X_WRITE_WATCH=0` ou se `arena` usar `memfd`/`CreateFileMapping` com alias de `0x00/0x20/0x30/0x80/0xA0`, todos os espelhos funcionam a velocidade nativa sem trap.

2. **Tratamento de Watchpoints (`VCS_WATCH` / `VCS_RWATCH`) sem ramificação no caminho quente:**
   - Hoje, `g_ps2WriteWatch` exige comparar contra `g_ps2FastReadLimit` em toda instrução mesmo quando **nenhum watch está armado (`99.999%` das execuções de jogadores)**!
   - Com a Arena Virtual:
     - Quando `VCS_WATCH`/`VCS_RWATCH` são armados em runtime (`debug/watch.cpp` / `rig.cpp:715`), marcar apenas as páginas OS de 4 KB afetadas como `PAGE_READONLY` (write watch) ou `PAGE_NOACCESS` (read watch) + ativar flag de slow-path por trap/emulação single-step.
     - No modo normal (sem watchpoint armado), o caminho rápido não consulta nenhuma variável global e não executa nenhum `if`.

3. **Integração com `src/debug/crash.cpp` (ORDEM DE HANDLERS CRÍTICA):**
   - `src/debug/crash.cpp:227` registra `AddVectoredExceptionHandler(1, &onFirstChance)` quando `VCS_CRASH_FIRST_CHANCE` está setado, e `SetUnhandledExceptionFilter(&onUnhandled)` no Windows; no Linux (`crash.cpp:238–243`), `sigaction` instala `onFatalSignal` para `{SIGSEGV, SIGBUS, SIGILL, SIGFPE}` com `SA_SIGINFO | SA_ONSTACK`.
   - O tratador da Arena Virtual **só deve capturar** exceções cujo `ExceptionInformation[1]` (Windows) / `si_addr` (Linux) caia estritamente em `[g_arenaBase, g_arenaBase + 4 GiB)` **e** cujo `RIP`/`PC` pertença a uma instrução de carga/armazenamento guest decodificável (ou rota de wrapper dedicado). Qualquer falha fora da arena ou sem contexto guest válido **deve** retornar `EXCEPTION_CONTINUE_SEARCH` (Windows) ou encadear para o handler anterior de `crash.cpp` (Linux) para nunca mascarar bugs reais em C++!
   - **Importante em Windows x64 / MSVC / Clang-MinGW:** se `ps2Read` virar acesso direto sem check, decodificar instruções x64 arbitrariamente no VEH pode ser frágil ante otimizações do compilador (ex: `movaps`/`movdqu` SIMD, escalas SIB, registradores R8-R15). Alternativa **100% imune a quebra de decodificação x64**:
     - Manter acesso direto sem branch apenas para `addr & 0x1FFFFFFFu`? **Cuidado!** Se você fizer `addr & 0x1FFFFFFFu`, você destrói I/O (`0x10000000`) e Scratchpad (`0x70000000`)!
     - Em vez disso, com arena de 4 GB sem máscara: para garantir que **nunca** precise decodificar instruções x64 arbitrárias no VEH, mapear I/O + espelhos ou via `ps2xRecomp` (onde `memoryHint` ou `isMmio` / registradores conhecidos já roteiam MMIO estático), **ou** envolver apenas acessos com proteção usando uma **única função/intrínseco de acesso com ABI conhecida** — mas isso reintroduziria call; logo, se usar VEH/SIGSEGV para I/O dinâmico + espelhos, **primeiro medir em runtime** quais PCs de `generated/ee/` acessam `>= PS2_RAM_SIZE` durante uma corrida inteira de `bench_avenue.py` + `missions.py`!
     - **Descoberta valiosa para testar antes:** se `< 50` PCs em todo o jogo acessam I/O (`0x10000000`) dinamicamente e quase tudo que vai acima de `0x08000000` é Scratchpad (`0x70000000`, que já estará mapeado na arena!), talvez `PS2Memory` nem dispare traps em gameplay após o boot — mas em I/O ou espelho eventual, o VEH precisa de um decodificador x86-64 testado (ex.: tabela ModRM/SIB + `REX` + VEX para `mov`/`movzx`/`movsx`/`movdqu`/`movups`), coberto por testes dedicados em `src/debug/selftest.cpp` (`read8/16/32/64/128`, `write8/16/32/64/128` sobre região MMIO simulada e página protegida)!

### 3.3 Arquivos e Gates de Verificação (Frente A)
- **Arquivos:** `third_party/PS2Recomp/ps2xRuntime/include/ps2_runtime_macros.h`, `third_party/PS2Recomp/ps2xRuntime/include/ps2_runtime.h`, `third_party/PS2Recomp/ps2xRuntime/src/lib/ps2_memory.cpp`, `third_party/PS2Recomp/ps2xRuntime/src/lib/ps2_write_watch.cpp`, `third_party/PS2Recomp/ps2xRuntime/src/lib/ps2_runtime.cpp`, `src/debug/crash.cpp`, `src/debug/watch.cpp`, `src/debug/selftest.cpp`, `docs/PS2RECOMP_PATCHES.md`, `docs/PROGRESS.md`.
- **Switch Regra 1 (proposto):** `PS2X_DIRECT_ARENA=0` (força reserva/cheque legado `ps2Read` com `g_ps2FastReadLimit`).
- **Validação:**
  - Novos testes unitários em `src/debug/selftest.cpp`: leitura/escrita MMIO (`0x10000000`), Scratchpad (`0x70000000`), espelhos (`0x20000000`/`0x80000000`), topo 16B, watchpoint armado/desarmado, e verificação de encadeamento de crash real fora da arena.
  - `VCS_SELFTEST=exit PS2X_RHI_DEBUG=1 PS2X_HIDDEN=1` (4 backends).
  - `tools/scenes.py compare`, `tools/hdworld_missions.py`, `tools/bench_avenue.py --rounds 2` (comparar `game_ms` com `PS2X_DIRECT_ARENA=0` vs `1` em `--opt lto`).

---

## 4. Frente B — Overhaul de Codegen do `ps2xRecomp` (`Passo 3.3`) & Fast Dispatch da Script VM (`Passo 3.2`)

**Alvo:** Reduzir tráfego de memória em `R5900Context` (`ctx->r[]`/`ctx->f[]`), cheques redundantes de `eeCheckpointDue()` e despacho de script VM (`-2.3 a -4.0 ms` combinados).

### 4.1 Passo 3.3 — Melhorias em `third_party/PS2Recomp/ps2xRecomp/`

Estado atual verificado nos arquivos do recompilador:
- `third_party/PS2Recomp/ps2xRecomp/src/lib/fpu_translator.cpp` (linhas 29–141): toda instrução FPU lê e escreve direto em `ctx->f[reg]` (ex.: `ctx->f[fd] = FPU_ADD_S(ctx->f[fs], ctx->f[ft]);`).
- `third_party/PS2Recomp/ps2xRecomp/src/lib/instruction_translator.cpp` (linhas 1–90, 208–211): usa `GPR_U32(ctx, ...)` / `SET_GPR_*(ctx, ...)` direto sobre `ctx->r[]`. Como `rdram` e `runtime->` estão no mesmo escopo e `ctx` é ponteiro passado para fora em qualquer chamada, o LLVM/Clang não consegue promover `ctx->r[]`/`ctx->f[]` a registradores x64 através de chamadas ou escritas potenciais em memória que não sabem se não apelam para `ctx`.
- `third_party/PS2Recomp/ps2xRecomp/src/lib/function_emitter.cpp` (linhas 1–250): possui controle `restrictCtxEnabled` e `leanPcEnabled`.
- `third_party/PS2Recomp/ps2xRecomp/src/lib/control_flow_emitter.cpp` (linhas 205–217): emite `if (runtime->eeCheckpointDue()) { return; }` incondicionalmente em **toda** back-edge (`target <= sourcePc && !isCallLikeEdge()`).

**Otimizações especificadas em 3 sub-passos:**

1. **Sub-passo 3.3a — Promoção Local de Registradores GPR/FPR por Bloco Básico (`register_caching`):**
   - **Escopo seguro:** por **bloco básico estático** (sequência linear entre labels de salto/entrada e o próximo terminador de bloco `branch`/`jump`/`jal`/`jalr`/`syscall`). Dentro de um bloco básico sem chamadas (`jal`/`jalr`) e sem acesso a `ctx` por fora, nenhum código externo observa `ctx->r[]` ou `ctx->f[]`!
   - **Atenção a `ps2TraceGuestWrite` / `ps2ReadChecked`:** se `ps2ReadChecked` / `ps2WriteChecked` receberem `ctx` (ex.: para capturar `ctx` em logs de watchpoint ou `ps2ReportUnlistedResume`), e houver chance de abort/unwind dentro do bloco:
     - Com `PS2X_DIRECT_ARENA=1` ou no caminho rápido de memória, `std::memcpy(rdram + addr, ...)` **não** lê `ctx`.
     - Apenas o ramo frio `[[unlikely]]` (`ps2ReadChecked`/`ps2WriteChecked`) ou um `jal`/`jalr`/`syscall`/exceção precisa que `ctx->r[]`/`ctx->f[]` estejam sincronizados antes de desviar ou retornar!
   - **Algoritmo em `FunctionEmitter`:**
     - Antes de emitir cada bloco básico (entre labels conhecidos no `ControlFlowAnalyzer`), coletar conjunto de registradores GPR (`1..31`) e FPR (`0..31`) referenciados no bloco.
     - Para cada registrador lido no bloco (>= 1 leitura), carregar no topo do bloco em variável local tipada (`__m128i loc_rX = ctx->r[X];` ou escalares `uint64_t` quando todo o bloco só usa 64-bit baixo, ou `float loc_fY = ctx->f[Y];`).
     - Reescrever leituras/escritas no bloco para operar sobre `loc_*`, rastreando bitmask `dirtyGpr` / `dirtyFpr`.
     - Antes de qualquer chamada (`jal`, `jalr`, `runtime->dispatchGuestBranch`, `ps2ReadChecked`/`ps2WriteChecked` via helper `spillLiveRegs()`), ou na saída do bloco (`branch`/`jump`/`return`), gravar de volta **apenas** os registradores em `dirtyGpr` / `dirtyFpr` naquele caminho!
     - **Atenção à delay slot e `emitResumeFromDelaySlotEntry()` (`control_flow_emitter.cpp:182–203`):** checkpoints podem retomar no endereço do delay slot (`if (ctx->pc == delayPc())`); portanto, qualquer promoção local de bloco **nunca** pode cruzar uma entrada de resume label ou pular o commit de registradores modificados antes do checkpoint de retorno!
   - **Gate:** flag de recompilação em `game/vcs/vcs.toml` (ex: `local_reg_cache = true`), permitindo reverter para código sem cache local na comparação A/B e verificar `tools/recompile.py --check`.

2. **Sub-passo 3.3b — Poda Segura de `eeCheckpointDue()` em Loops Curtos / Folhas (`control_flow_emitter.cpp:205–217`):**
   - **Regra de segurança:** nunca remover todos os checkpoints de loops potencialmente infinitos ou que sincronizam I/O (`VIF1_STAT`, `GIF_STAT`, `WaitSema` loops — `WaitSema` e `PS2` semáforos dependem de interrupções/scheduler para sair!).
   - **Quando É seguro podar ou espaçar:**
     - Loops **estaticamente limitados pequenos** (ex.: contador `addiu/slti` de vetor 3D / matriz / 4–16 iterações sem chamadas e sem leitura I/O) ou blocos internos com back-edge que só chamam aritmética pura / cópias pequenas e têm < N instruções no corpo: substituir `eeCheckpointDue()` na back-edge interna por um check após o loop ou contador simples (ex: apenas checar a cada 16/32 iterações via contador local, ou omitir em loops provadamente acíclicos/limitados por constante `<= 64`).
     - Nunca omitir `eeCheckpointDue()` se o corpo do loop chamar funções desconhecidas, `jalr`, ou ler endereços I/O (`0x10000000+` / `isMmio`), para nunca travar `EeScheduler` nem causar falsos positivos de freeze em `src/game/vcs_diag.cpp` (watchdog 8 s).

3. **Sub-passo 3.3c — Fast-FPU Seletivo vs. Exatidão PS2 (`#103 LAN_B6` & `VU0`):**
   - `fpu_translator.cpp` usa `FPU_ADD_S`, `FPU_SUB_S`, `FPU_MUL_S`, `FPU_DIV_S` etc., implementados na runtime para lidar com formato R5900 (sem denormais / overflow clamp em `±3.4028235e38` em vez de `Inf`, `NaN` não propagando como IEEE padrão).
   - **Regra inegociável:** nunca ativar `-ffast-math` globalmente (violaria `#103 LAN_B6`, física de veículos e `ps2_float_semantics_tests.cpp` da Task 6.5)!
   - O que **é seguro**: verificar via `VCS_PROFILE` quais funções compilam `FPU_*` mais quentes onde `ps2_fadd`/`ps2_fmul` disparam chamadas `slow` por denormais/zeros (como aconteceu no Passo 1.1 com `0x003C4170`!), e garantir que o path rápido inline de `FPU_ADD_S`/`FPU_MUL_S` no header tenha branch prediction limpa (`[[likely]]` para floats finitos normais/zero exato, tratando `(bits & 0x7F800000) == 0 && (bits & 0x007FFFFF) != 0` fora da linha no slow helper) **e** seja coberto pelos testes `ps2_float_semantics_tests.cpp` + `hdworld_missions.py` + `LAN_B6` / `framerate_audit.py`.

4. **Observação sobre `register_split = 10` (`game/vcs/{overrides,vcs}.toml`):**
   - Após qualquer edição em `ps2xRecomp`, executar `python tools/build.py --recompile --reconfigure` e depois `python tools/build.py --opt lto`, validando `python tools/recompile.py --check`. Lembrar que mudanças em headers incluídos por `generated/` recompilam ~10 min, portanto agrupar mudanças de `ps2xRecomp` em lotes bem testados antes via `tests/` / `selftest`.

### 4.2 Passo 3.2 — Otimização da Script VM (`FUN_002560D8`)

Estado atual verificado:
- `src/game/vcs_overrides.cpp:1436–1441`: `FUN_002560d8` (`CRunningScript::ProcessOneCommand`, `0x002560D8..0x0025617C`, `164` bytes no ELF) hoje roda interceptada apenas quando `traceScriptCommand` precisa atualizar `g_currentScript`, chamando em seguida `FUN_002560d8_0x2560d8(...)`. Representa `~0.9%` self da `GameThread` (subindo até ~`3.0%` inclusivo com despacho).
- `docs/PERFORMANCE.md:1395–1397` documenta uma **armadilha crítica já identificada**:
  > *"natively it would be a guest tail call into the handler, but the original sign-extends the handler's byte result after `jalr` - the tail call skips that, so it needs a return through the original's tail (`0x256164`) or proof that every handler returns a clean byte."*

**Plano de implementação para `0x002560D8`:**
1. Decompilar `0x002560D8..0x0025617C` com `python tools/eedecomp.py 0x2560d8 --out build/analysis/decomp/` e inspecionar cada instrução de `0x2560D8` até `0x25617C` (leitura do opcode `u16` no script IP, incremento de IP, cálculo da tabela de handlers por grupo `opcode / 100`, execução indireta do handler, e o epílogo `seb` / `sll 24 + sra 24` em `0x256164`).
2. Implementar em `src/game/vcs_overrides.cpp` (ou `src/game/vcs_script_vm_native.cpp`):
   - Preservar `g_currentScript = a0` (para `VCS_TRACE_TELEPORT`/`VCS_TRACE_PED_REMOVE` e `vcs_script.cpp`).
   - Cachear a tabela de despacho em ponteiros `PS2Runtime::RecompiledFunction` resolvidos via `runtime->lookupFunction(...)` na primeira chamada (evitando `dispatchGuestBranchSlow` + hash lookups indiretos a cada opcode SCM!).
   - Executar o handler preservando `$sp`, `$s0..$s7`, `$ra`, e aplicar explicitamente a extensão de sinal de 8 bits (`static_cast<int8_t>(GPR_U32(ctx, 2) & 0xFFu)` -> `SET_GPR_S32(ctx, 2, ...)`), **ou** validar via verificador dual (`VCS_NATIVE_SCRIPT_VM_VERIFY=1`) que `$v0` e todos os campos da struct `CRunningScript` (`+0x10` IP, flags condicionais, etc.) batem bit a bit com `FUN_002560d8_0x2560d8` durante missões + script stress!
   - **Rule 1 fallback (proposto):** `VCS_NATIVE_SCRIPT_VM=0` (e `VCS_NATIVE_SCRIPT_VM_VERIFY=1`).

---

## 5. Frente C — Engenharia Reversa & Port Nativo de Colisão (`Passo 1.3`) e Hotspots de Entidades

**Alvo:** Remover o restante dos principais self/inclusive hotspots da `GameThread` (`-1.5 a -2.5 ms`).

### 5.1 Passo 1.3 — `FUN_0034FD60`, `FUN_0012A278`, `FUN_002B7A10` (Varredura de Colisão de Setores/Entidades)
- **Contexto já existente em `src/game/`:**
  - `entitySphereTestNative` (`0x003C4170`, `src/game/vcs_overrides.cpp:769–850+`) **já** faz o teste de esfera em SSE.
  - `runProcessColNative` (`0x002B8ED0`, `src/game/vcs_collision_native.cpp`) **já** faz `CCollision::ProcessColModels` em SSE + `Vu0RoundGuard`.
- **O que falta (`game/vcs/functions.csv:599, 4429, 6053`):**
  - `FUN_0034FD60` (`0x0034FD60..0x003537E0`, **`14,976` bytes** — maior função individual restante em self `%` no `VCS_PROFILE` com `0.9%` self / `~8.4%` inclusivo): varre as listas de setores de colisão (`buildings`, `vehicles`, `peds`, `objects`) ao redor de uma entidade em movimento (`CWorld::ProcessEntityCollision`).
  - `FUN_0012A278` (`0x0012A278..0x0012A6DC`, `1,124` bytes) e `FUN_002B7A10` (`0x002B7A10..0x002B7E88`, `1,144` bytes): auxiliares diretos da pipeline de varredura/caixa/contato.
- **Execução detalhada:**
  1. Decompilar `python tools/eedecomp.py 0x34fd60 0x12a278 0x2b7a10 0x348d44 --out build/analysis/decomp/`.
  2. Documentar em `docs/game-internals.md` os offsets exatos de `CPhysical`, `CPtrList` de colisão por setor, flags de colisão/isenção (`entity + 0x48` etc.) e ordem de iteração (crítica para determinismo de resposta entre múltiplas colisões simultâneas!).
  3. Portar para `src/game/vcs_collision_native.cpp`:
     - Evitar idas repetidas ao código recompilado para chamar `0x003C4170` e `0x002B8ED0`: chamá-los **diretamente em C++** sem passar por `dispatchGuestBranch` / trampolins de `R5900Context`!
     - Para ponteiros de resposta/subfunções virtuais de colisão que permaneçam guest (`ProcessCollision` virtual, etc.), envolver o trecho corretamente ou estruturar hooks que não violem a Regra 2 (ver padrão `CheckpointDeferGuard` apenas se estritamente necessário e com fallback limpo).
     - Manter `VCS_NATIVE_COL=0` (fallback Rule 1) e `VCS_NATIVE_COL_VERIFY=1` (comparação bit-a-bit contra `FUN_0034fd60_0x34fd60`, exigindo **`0` diffs** antes de habilitar por padrão!).

### 5.2 Hotspots Quentes de Veículos & Peds (`0x141FE8`, `0x13A0A0`, `0x1F4BF0`)
Endereços verificados em `game/vcs/functions.csv`:
- `FUN_00141FE8` (`0x00141FE8..0x0014C308`, **`41,760` bytes**, `CAutomobile::PreRender` — `~0.7–1.2%` self): calcula matrizes de rodas, suspenção, portas, luzes e partículas (`vcs_particle_timing.cpp:95`).
- `FUN_0013A0A0` (`0x0013A0A0..0x001402D4`, **`25,136` bytes**, `CAutomobile::ProcessControl` — `~0.5–0.6%` self, `~4.4%` incl.): contém hook de sirene em `0x13E5EC` (`vcs_siren_timing.cpp:3`) e partículas de fogo/fumaça (`vcs_particle_timing.cpp:60`).
- `FUN_001F4BF0` (`0x001F4BF0..0x001F93B0`, **`18,368` bytes**, `CPed::ProcessControl` — `~0.6%` self, `~8.8%` incl.).

**Abordagem recomendada (não reescrever 85 KB às cegas!):**
1. Usar `VCS_PROFILE=10` **depois** das Frentes A e B para obter o breakdown de hot-blocks dentro de `0x141FE8`, `0x13A0A0` e `0x1F4BF0` (ou `VCS_PROFILE_CALLERS`).
2. Portar primeiro os helpers folha chamados por eles (transformações de matriz/quatérnio, projeções de roda/terreno, cálculo de sombra/faróis) em vez de tentar substituir `0x13A0A0` monoliticamente (o que colidiria com patches inline em `0x13E5EC` de `vcs_siren_timing.cpp`!).
3. Aplicar **Frente D (Simulation LOD)** abaixo para reduzir o número de entidades chamando `0x13A0A0` e `0x1F4BF0` a cada quadro!

---

## 6. Frente D — Simulation LOD Adaptativo & Conclusão do Handover de Crowd Bands (`Passo 2.3`)

**Alvo:** Reduzir chamadas desnecessárias a `ProcessControl` / AI / física em trânsito/pedestres distantes (`-1.0 a -2.0 ms` em cenários cheios como Little Havana).

### 6.1 Diagnóstico Atual
- `docs/PERFORMANCE.md` e `docs/NATIVE_CXX_REWRITE.md` mostram que mesmo com `Crowd Bands = 1`, `bench_avenue.py` registra `84–105` peds (`40–53 < 200 m`) e `65–71` veículos ativos ao redor do jogador.
- Em `docs/CROWD_BANDS_PLAN.md` (linhas 91–100+), o handover **walker -> real** ainda referencia `FUN_002B17A8`, `FUN_002B2908`, `FUN_00268048`, `FUN_002B35B0`, `FUN_002B3B90`, `FUN_002B3C80`, enquanto peds reais na banda `75–200 m` continuam pagando física completa (`CPed::ProcessControl`) e skinning.

### 6.2 Design Proposto (`VCS_SIM_LOD`)
1. **Medição prévia obrigatória:** rodar `tools/gamectl.py gameinfo` / `popview` / `distancestate` em Little Havana (`redwood`) e `bench_avenue` para tabular a distribuição real de distância (`<35m`, `35–80m`, `80–200m`) dos `70–100` peds e `40–70` carros que chamam `ProcessControl` por frame.
2. **Time-Slicing Seguro de Entidades Ambientais (`src/game/vcs_sim_lod.{h,cpp}`):**
   - Interceptar `CAutomobile::ProcessControl` (`0x0013A0A0`), `CBike::ProcessControl` (`0x00337208`) e `CPed::ProcessControl` (`0x001F4BF0`) **somente** para entidades que atendam a **TODOS** estes critérios de segurança:
     1. Não é o jogador nem veículo atual do jogador;
     2. `createdBy == 1` (`RANDOM`, nunca `MISSION == 2`, nem perseguidor/cops/gangue em combate ativo, nem ator com script handle ativo);
     3. Distância `d > nearRadius` (ex: `> 45–60 m` ou fora do frustum ampliado além de `30 m`);
     4. Velocidade/estado não está em colisão ou queda livre crítica.
   - **Ação:** atualizar física/AI em taxa reduzida (`1/2` ou `1/3` dos frames em ciclo alternado por slot do pool `(slot & 1) != (frame & 1)`), compensando localmente `CTimer::ms_fTimeStep` (`0x004CD110`) apenas durante a execução daquele entity step (restaurando antes de retornar!).
   - **Cuidado crítico com `CTimer::ms_fTimeStep`:** veículos/peds no time-sliced slot que recebem `dt * 2` precisam manter compatibilidade com `vcs_physics_timing.cpp` e limites de estabilidade (ex.: nunca ultrapassar passo de `1/25 s` efetivo por invocação, portanto `time-slice 2x` só deve rodar quando FPS host `>= 50 fps`, onde `dt_efetivo <= 1/25 s`!).
3. **Ajuste de Raios em `Crowd Bands` (`src/game/vcs_distant.cpp` / `src/game/vcs_distance.cpp`):**
   - Testar os switches já existentes `VCS_CROWD_NEAR` e `VCS_CROWD_MID` (`VCS_CROWD_BANDS=1`) e completar a redução da banda média (ex.: `100–200 m` → banda mais enxuta) entregando peds reais distantes mais cedo aos walkers leves (`VCS_CROWD_BANDS_LOG=1` + `tools/tour.py` para checar ausência de pop-in).
4. **Regra 1 & Autenticidade:**
   - Expor configuração clara em `src/settings/` (ex.: `world.sim_lod`, desligado ou conforme política de autenticidade em `AGENTS.md` — mantendo switch proposto `VCS_SIM_LOD=0` sempre como kill-switch).

---

## 7. Frente E — GPU-Driven Milestone 4, GPU Skinning & Submissão RSL (`Passos 4.1 & 4.2`)

**Alvo:** Destravar o lado `RenderWorker` / `GsStage` / GPU quando a `GameThread` baixar de `5–6 ms` (`-3 a -5 ms` em `worker_ms` / `gs_ms` e eliminação dos `~1,545` draws individuais restantes).

### 7.1 E1 — Persistência de `GpuChunkMeta` e Delta Update de `GpuWorldConstants`
**Estado atual verificado em `third_party/PS2Recomp/ps2xRuntime/src/lib/gs/gs_hw.cpp` (linhas 3967–4133) e `src/render/shaders/gpu_cull.hlsl` (linhas 14–40):**
- Hoje, `prepareArenaBatch()` limpa `m_batchMetaTmp` e `m_batchConstTmp`, recalcula `GpuChunkMeta` (`64 bytes`) e `GpuWorldConstants` (`384 bytes`) **todo quadro** para cada chunk desenhado (`~2,263` chunks -> `~1.2 MB/frame` de memcpy + `updateBufferRegion` via CPU/GPU transfer, conforme `PERFORMANCE.md:1448`).
- **Solução:**
  1. Em `ArenaMesh` (entrada persistente em `m_arenaMeshes` criada no upload de malha em `gs_hw.cpp:1965`), armazenar diretamente um `chunkSlot` alocado por `SlotAllocator` (igual `visSlot` já existente!).
  2. Gravar `GpuChunkMeta` (`boundingSphere`, `aabbMin`, `aabbMax`, `firstIndex`, `indexCount`, `baseVertex`) **uma única vez** na alocação do `ArenaMesh` em `m_chunkMetaBuf` (atualizando apenas `texSlot`/`samplerSlot`/`flags` se o material daquela instância de chunk variar, ou mantendo chave `(meshKey, texSlot, samplerSlot, flags)`).
  3. Separar as matrizes globais de frame/câmera (`nat[0..3]`, `nat[11..14]`, `fogColor`, `nat31`) do estado estático por chunk ou usar geração/hash de `GpuWorldConstants` em `m_chunkConstsShadow[chunkSlot]` para só chamar `updateBufferRegion` nos ranges contíguos que realmente mudaram entre quadros (`dirty`).
  - **Fallback Rule 1 (proposto):** `PS2X_ARENA_PERSISTENT=0`.

### 7.2 E2 — `LitArena` & Instancing / Indirect Batching para `VcsLit` (~1,545 draws/frame)
**Estado atual verificado em `gs_hw.cpp:1981–2035, 8132–8151` e `src/game/vcs_hle_world.cpp:2590–2660`:**
- `GSNativeDraw::VcsLit` já possui caminho instanciado (`s.mode = 5`, `vs_lit_inst` em `gs_draw.hlsl`) usando `m_instanceCb`, mas `vcs_hle_world.cpp` (`drawNativeRigid`) **só agrupa instâncias para `drawProxies`**! Todo veículo, poste, palmeira, objeto de rua e prop dinâmico emite um `GSNativeDraw::VcsLit` individual, somando `~1,545` RHI draws/frame pós-M3.
- **Solução:**
  1. Na `RenderWorker` / `gs_hw.cpp`, agrupar draws `VcsLit` **rígidos não-transientes com mesmo `(meshKey, state pipeline, texKey)`** dentro de um frame em um único draw instanciado (`instanceCount > 1`), ou registrá-los numa `LitArena` (VB/IB persistente + `StructuredBuffer<GpuLitInstance>`).
  2. Cuidado com transparência / ordenação: **somente** mesclar `VcsLit` opacos ou alpha-tested com `zwrite = ON` dentro do mesmo pass sem draws intermediários de alpha dependente de ordem (`orderIndep`), preservando a ordem exata quando `abe = 1 && !zwrite`!
  - **Fallback Rule 1 (proposto):** `PS2X_LIT_BATCH=0`.

### 7.3 E3 — GPU Skinning Real (`VcsSkinned`, `Passo 4.1`)
**Estado atual verificado em `src/game/vcs_hle_world.cpp:295–403, 1820, 2857`:**
- `skin()` em `vcs_hle_world.cpp:346–388` roda na CPU (SSE) na `RenderWorker` para todo pacote skinned (`0x1820` e `0x2857`), transformando `posBase`/`nrmBase` pelos `boneMatrices` em `vu + 0xA9..`, depois faz hash dos vértices já skinados (ou marca como transiente, destruindo cache de malha!), e submete como `VcsLit`!
- **Solução (`GSNativeDraw::VcsSkinned`):**
  1. **VB estático por geometria original (não-pós-skin):** em `drawNativeLit` / `vcs_hle_world.cpp`, construir a `meshKey` usando `posBase`, `nrmBase`, `uvBase` e `wBase` (índices/pesos **sem** os ossos!), armazenando vértices `SkinnedIn` no cache da GPU **uma única vez por modelo/submesh**:
     - `float3 pos` (quantizado/desquantizado do local)
     - `float3 uv`
     - `float3 nrm`
     - `uint4 boneIdx` (ou packed `R8G8B8A8_UINT`)
     - `float4 boneWeight`
  2. **Paleta de ossos dinâmica por draw:** enviar apenas as matrizes de ossos ativas daquela chamada (`float4 boneRows[N * 3]`, lidas de `vu + 0xA9..`) num `StructuredBuffer` / ring constant buffer de frame em `gs_hw.cpp`, indexado por `boneBaseOffset` no draw.
  3. **Novo `vs_skinned` em `src/render/shaders/gs_draw.hlsl`:** aplicar a soma ponderada de 4 ossos exatamente na mesma ordem matemática de `skinScalar` (`vcs_hle_world.cpp:296`), preservando `clipTest` / `SV_ClipDistance0` e iluminação `litVertex` idêntica!
  4. **Interação com `VCS_SKIN_VERIFY` e `PS2X_HLE_VERIFY=1`:** quando `PS2X_HLE_VERIFY=1` ou `VCS_SKIN_VERIFY=1` estiverem ativos, o path de CPU `skin()` continua rodando para validar os cálculos e `drawProxies` (que depende do mesh já posado do ped-template se usar pose congelada, ou reutiliza `boneBaseOffset` do ped-template no `vs_skinned` instanciado!).
  - **Fallback Rule 1 (proposto):** `PS2X_GPU_SKIN=0`.

### 7.4 E4 — Submissão RSL Fase 3 & 4 (`Passo 4.2` — `docs/RSL_SUBMISSION.md:196–212`)
- **Decodificação direta de texturas `.XTX` para GPU (`RSL` Fase 3):** converter rasters `PSMT4`/`PSMT8` + CLUT direto para texturas GPU no carregamento/streaming e pular uploads redundantes para a GS VRAM de 4 MB quando o shader já ler a textura nativa diretamente (switch proposto `VCS_RSL_DIRECT_TEX=0` fallback).
- **Esvaziamento do chain VIF1 (`RSL` Fase 4):** mover efeitos restantes (`PATH2` reflection map, coronas, Z-clear, `Im2D` restantes) para ops nativas ordenadas mantendo exatamente os pontos de resolve intermediário de framebuffer (`bloom` e `reflection map`, conforme `RSL_SUBMISSION.md:223–224`).

---

## 8. Frente F — PGO Final (`Passo 4.3`) & Bateria Obrigatória de Aceitação

Somente após estabilizar as Frentes A–E:
1. Treinar perfil PGO completo (`--opt pgo --train`) cobrindo intro, Little Havana, Ocean Beach, tiroteio com explosões/fogo, cutscenes e menu.
2. Compilar build final (`--opt pgo` e `--opt lto` para comparação).

### Protocolo Completo de Verificação (Gate Final Obrigatório)

Todos os comandos abaixo devem rodar em `--opt lto` (ou `--opt pgo` quando aplicável), após a última edição, em modo `--hidden`:

1. **Integridade estática e build:**
   - `python tools/env_switch_check.py --strict` (`0` switches não documentados em `docs/PROGRESS.md`)
   - `python tools/recompile.py --check` (`generated code is current`, se `ps2xRecomp` foi alterado)
   - `python tools/vu1_recomp.py --self-test`
   - `python tools/shaderc.py --check` (após mudanças em `gs_draw.hlsl` / shaders HLSL!)
   - `python -m unittest discover -s tests -v`
   - `python tools/check_platform_rules.py`
2. **Self-test nos 4 backends RHI:**
   - `VCS_SELFTEST=exit PS2X_RHI_DEBUG=1 PS2X_HIDDEN=1` com `VCS_RHI=null`, `d3d11`, `d3d12` e `vulkan` → **`0 failure(s)`** e **`0` erros/warnings de validação D3D11/D3D12/Vulkan**.
3. **Verificadores de paridade bit-a-bit (`0 diffs`):**
   - `VCS_NATIVE_COL_VERIFY=1`, `VCS_NATIVE_SPHERE_TEST_VERIFY=1`, `PS2X_VU0_VERIFY=1`
   - `VCS_NATIVE_RENDERER_VERIFY=1`, `VCS_NATIVE_RSL_RENDER_VERIFY=1`, `PS2X_HLE_VERIFY=1`, `VCS_SKIN_VERIFY=1`
   - `VCS_NATIVE_SCRIPT_VM_VERIFY=1` (se implementado no Passo 3.2)
4. **Regressão visual & gameplay:**
   - `python tools/scenes.py compare <ref> <new>` (`8/8 ok`)
   - `python tools/hdworld_missions.py` (`6/6 PASS`)
   - `python tools/cutscene_check.py` (`PASS`)
   - `python tools/framerate_audit.py --steps 30,60,144` (incl. `LAN_B6` / `#103` se FPU/codegen foi alterado)
   - `python tools/controls_check.py` & `python tools/menu_check.py`
5. **Benchmarks A/B comparativos (`--opt lto`):**
   - `python tools/bench_avenue.py --rounds 2` em **4K nativo** e **4K FSR 1 `67%`** (`VCS_UPSCALE=1 VCS_RENDER_PCT=67`), alternando cada frente ligada vs desligada via seu switch Rule 1 (`=1,0`).
   - `python tools/bench.py` (todos os 6 cenários) e `python tools/cruise.py run` (conferir zero aumento de hitches / `max ms`).
   - `VCS_PROFILE=10` antes e depois em Little Havana para comprovar mudança real da distribuição de amostras da `GameThread` e `RenderWorker`.

---

## 9. Prompt Pronto para Entrega ao Próximo Agente

```text
Você vai executar a próxima frente de otimização de desempenho na branch exp/native-cxx deste repositório (`D:\Games\vcs-agent`) para eliminar o gap de CPU (GameThread) e submissão/GPU (RenderWorker/RHI) frente a ports C++ nativos.

Antes de escrever qualquer código, leia obrigatoriamente:
1. `AGENTS.md` (especialmente Regra 1 de switches de fallback `VCS_*`/`PS2X_*`, Regra 2 de hooks/CheckpointDefer, regra de não commitar ELF/ISO/`generated/`/`build/`, e uso de `ps2_host_std.h` em hot paths).
2. `docs/NATIVE_CXX_REWRITE.md` (contrato de registro passo a passo, estado atual e baseline).
3. `docs/superpowers/plans/2026-12-15-performance-parity-next-front.md` (sua especificação técnica mestre — Frentes A a F).

Ordem estrita de execução (não pule para GPU/RenderWorker antes de baixar a `GameThread`, pois com FSR 1 a 67% a `GameThread` já é o teto de FPS):
- Fase 1: Frente A (`Passo 3.1` — Arena Virtual Direta para RDRAM/Scratchpad + remoção do branch por acesso mantendo compatibilidade total com `PS2X_WRITE_WATCH`, `VCS_WATCH`, espelhos e `src/debug/crash.cpp`, com switch `PS2X_DIRECT_ARENA=0`).
- Fase 2: Frente B (`Passo 3.3` — cache local de registradores por bloco básico + poda segura de `eeCheckpointDue()` em loops curtos no `ps2xRecomp` + `--recompile` + `Passo 3.2` fast dispatch em `FUN_002560D8` preservando retorno `0x256164` / extensão de sinal de 8 bits).
- Fase 3: Frente C (`Passo 1.3` — decompilar com `tools/eedecomp.py` para `build/analysis/decomp/` e portar `FUN_0034FD60` / `0x12A278` / `0x2B7A10` em `vcs_collision_native.cpp` com `_VERIFY=1` = 0 diffs) + hotspots de entidades após re-perfilar com `VCS_PROFILE=10`.
- Fase 4: Frente D (`Passo 2.3` — Simulation LOD seguro para entidades ambientais distantes e conclusão de handover de Crowd Bands).
- Fase 5: Frente E (GPU-Driven Milestone 4: persistência de `GpuChunkMeta`/`GpuWorldConstants` sem rebuild de 1.2 MB/frame em `prepareArenaBatch`, batching/instancing `VcsLit`, `VcsSkinned` com GPU Skinning removendo `skin()` da `RenderWorker`, e avançar `RSL_SUBMISSION.md` Fase 3/4).
- Fase 6: Frente F (`--opt pgo --train` + bateria final completa de selftests nos 4 backends, verificadores `*_VERIFY=1`, `scenes.py`, `hdworld_missions.py`, `bench_avenue.py` 4K + FSR 67%).

Regra de ouro: execute todos os testes e benchmarks em `--opt lto` e modo `--hidden` (`PS2X_HIDDEN=1`), nunca toque no memory card real do usuário, valide cada etapa antes de avançar para a próxima e atualize `docs/PROGRESS.md`, `docs/game-internals.md`, `docs/PS2RECOMP_PATCHES.md` e `docs/NATIVE_CXX_REWRITE.md` a cada passo.
```
