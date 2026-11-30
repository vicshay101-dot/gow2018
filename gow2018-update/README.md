# gow2018-update — Correção do crash pós-logos (ShaderComp / Turnip)

## Diagnóstico (android-game.log + aot-misses.log)

O jogo **passa das logos**, começa a streamar assets (texpack, lodpack, soundbanks, .as, .wad) e renderiza frames (~29 FPS em 640×360 nativo → 1280×720), mas **morre com SIGSEGV** na thread `gow3:ShaderComp`:

```
Host fault (signal 11) in .../libvulkan_freedreno.so+0xa1321c
  thread='gow3:ShaderComp' tid=5013
  fault_addr=0x800112806890
```

Contexto no log:

| Sintoma | Valor / observação |
|--------|---------------------|
| GPU | Turnip Adreno (TM) 735 (`adreno7xx`) |
| Resolução | Native 640×360, output 1280×720 (fork ativo) |
| Sombras / MB / SSR | Já desligados pelo fork |
| RSS no crash | ~2842 MiB (MemAvailable caiu para ~2702 MiB) |
| HOST MMAP FAILED | Dezenas de `errno=12 (Out of memory)` em `0x9900000000` |
| Threads quentes | ShaderComp ×2 (~37–38%), DrawRec, TexStream, GpuComm |
| AOT misses | Vários `kind=patched` (fallback CPU) — não são a causa do SIGSEGV no driver |

Causa mais provável: **compilação concorrente de shaders no Turnip sob pressão de memória/VA**, com ponteiro inválido dentro do driver. O path de captura assíncrona de shaders + vários workers de draw/prepare agrava.

## O que este update faz

Arquivos em `gow3port/`:

1. **`gow3.ini`** — preset conservador para Adreno 7xx / Turnip:
   - `dmem_mb=3072` (reduz reserva agressiva)
   - `frame_limit=30`
   - `draw_workers=1` / `compile_workers=1` (menos paralelismo no compilador)
   - `deferred_readback=0`, `readback_linear=0`, `shadows=0`, `object_motion=0` (já estavam, reforça)
   - `async_shader_capture=0` (evita a fila de captura que estava com waits altos)
   - `cs_coalesce=1`, `hot_pages=1` mantidos

2. **`gow3.env`** — variáveis de ambiente equivalentes + Turnip:
   ```
   TU_DEBUG=sysmem,nolrz
   MESA_SHADER_CACHE_DIR=...
   GOW3_GPU_CPU_BUDGET=compile=1,capture=0,android=1
   GOW3_ASYNC_CAPTURE=0
   GOW3_FAULT_WINDOW=1024
   ```

3. **`aot-extra-entries.txt`** — lista limpa dos offsets de AOT miss (`kind=patched`) para alimentar `bb-recomp --extra-entries` se você recompilar o AOT depois.

## Como instalar no dispositivo

O zip deve ser extraído de forma que o conteúdo de `gow3port/` fique em:

```
/data/user/0/<seu.package>/files/gow3port/
```

(no log atual o package é `com.ludashi.aibench` e o path base é  
`/data/user/0/com.ludashi.aibench/files/gow3port/`)

Passos:

1. Force-close do app.
2. Extraia o zip (ou copie `gow3.ini` + `gow3.env` para o `gow3port/` do app).
3. (Opcional) limpe o cache de shaders do Mesa se existir em `~/.cache/mesa_shader_cache` dentro do sandbox do app.
4. Abra o jogo de novo e colete log se ainda crashar.

## Como aplicar no GitHub (vicshay101-dot/gow2018)

Copie para a branch `android` (ou a branch que você usa):

```
gow2018-update/README.md          →  gow2018-update/README.md
gow2018-update/gow3port/gow3.ini  →  gow3port/gow3.ini   (ou gow3.default.ini se preferir)
gow2018-update/gow3port/gow3.env  →  gow3port/gow3.env
gow2018-update/aot/aot-extra-entries.txt →  aot/aot-extra-entries.txt
```

Se o launcher já faz source de `gow3.env` no `run-bionic.sh` / `run-gow3.sh`, as variáveis entram automaticamente. Caso contrário, garanta no script de launch:

```sh
[ -f "$base/gow3.env" ] && . "$base/gow3.env"
```

## Se ainda crashar

1. Teste `TU_DEBUG=sysmem,flushall` (mais lento, mais estável em vários Adreno 7xx/8xx).
2. Reduza ainda mais: `dmem_mb=2048` e `compile_workers=0` (compile síncrono).
3. Troque o Turnip (build mais recente de freedreno-CI / AdrenoTools) se o bundled estiver antigo.
4. Envie o novo `android-game.log` completo (especialmente as linhas após o último Heartbeat e o backtrace do Host fault).

## Observação

Isto é mitigação de configuração. O SIGSEGV dentro de `libvulkan_freedreno.so` é bug do driver (ou de input inválido do runtime de shaders). As flags reduzem a superfície de crash enquanto o path de compile/captura não for endurecido no código.