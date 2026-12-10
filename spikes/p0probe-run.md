# p0probe no POCO F3 — como rodar

Sonda do que o host permite (`spikes/p0probe.c`): testa as instruções arm64e,
o prctl de PAuth, o seccomp por PC e a memória. É o primeiro passo empírico da
Fase 2 — diz, em minutos, quais instruções dão SIGILL no Kryo 585, se o
seccomp por PC funciona no 4.19 da Xiaomi e se a reserva de 8..64 GiB funciona.

## Binário

`build/p0probe` — ELF aarch64 estático (stripped), 422.064 bytes, build
canônico com o NDK r29:

```
$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android33-clang -O2 -static spikes/p0probe.c -o build/p0probe
$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-strip build/p0probe
```

NDK em `~/dev/env/android-sdk/ndk/29.0.14206865/` (já extraído).

Verificado: `file` confirma ELF 64-bit LSB aarch64 estático, e o objdump
confirma as instruções certas no binário (`ldraa`, `pacga`, `fjcvtzs`
com os encodings `0xf8200400`, `0x9ac03000`, `0x1e7e0009`). Rodado sob
`qemu-aarch64-static -cpu cortex-a76` (ARMv8.2, sem PAuth/JSCVT — o
equivalente de bancada do Kryo 585): a saída bate exatamente com o
esperado acima (pacia/autia/xpaci/pacga/ldraa/fjcvtzs → SIGILL;
LSE/ldapr/fp16/dotprod/tpidrro/cntvct → ok). O seccomp por PC falha
sob qemu user-mode (`Invalid argument`) — no celular é que ele será
validado de verdade.

## Rodar no celular (precisa do Mateus — nada roda no aparelho sem ele)

Com o POCO F3 conectado por USB e o `adb` enxergando o aparelho
(`adb devices`), do diretório do worktree:

```
adb push build/p0probe /data/local/tmp/p0probe
adb shell chmod +x /data/local/tmp/p0probe
adb shell /data/local/tmp/p0probe
```

Saída esperada (o que importa é cada linha `ok` vs `SIGILL`):

```
ISA (instructions arm64e iOS code assumes):
  LSE cas                      ok
  LSE ldadd                    ok
  RCpc ldapr                   ok
  pacia (non-hint)             SIGILL     <- esperado: sem PAuth no SD870
  autia (non-hint)             SIGILL
  xpaci                        SIGILL
  pacga                        SIGILL
  ldraa                        SIGILL
  paciasp (hint)               ok
  fjcvtzs                      SIGILL
  fp16 fadd h                  ok
  dotprod sdot                 ok
  tpidrro_el0 read             ok
  cntvct_el0 read              ok
PAC keys disabled: ...         (esperado: falha no 4.19 — prctl 60 só existe no 5.13+)
memory:
  reserve 8..64 GiB: ok
  reserve shared cache base 0x180000000: ok
  memfd across fork + shared futex: ok
seccomp by instruction pointer:
  guest svc trapped=1 linux-nr(x8)=1 ret=42; host getpid still works: 1
```

O que reportar de volta: a saída completa (copiar e colar), principalmente
qualquer linha diferente do esperado acima.

## Observações

- O binário é estático (glibc) e não precisa de nada instalado no celular.
- Ele instala um filtro seccomp só no próprio processo e termina sozinho;
  não deixa nada rodando.
- Não mexe em nenhum arquivo do sistema — só lê `/proc` e faz `mmap`.
