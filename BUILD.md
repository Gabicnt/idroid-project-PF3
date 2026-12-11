# Build — iDroid PF3

Guia de build do porte do iDroid (`tiann/idroid`) para o POCO F3, mantido pela
equipe Build. Tudo aqui foi verificado nesta VM (Ubuntu 24.04.5 LTS, x86_64)
a partir de uma árvore limpa; nada é promessa — o que ainda não foi validado
está marcado como tal.

Base do código: `tiann/idroid` v0.3, commit `ae57c0a` (branch `pf3r/build` neste
worktree, rebase das 5 commits da `pf3/build` sobre a v0.3 em 2026-12-10). O relatório da auditoria (Fase 1) está em
`~/workspace/idroid-pf3/RELATORIO-FASE1.md`.

## 1. Toolchain (Passo 0)

Tudo instalado em `~/dev/env/` (fora do repo; os scripts acham os caminhos
padrão abaixo sem variáveis extras, exceto Go e Rust, que entram no `PATH`).

| Ferramenta | Versão verificada | Onde | Como foi instalado |
|---|---|---|---|
| Android NDK | **29.0.14206865** (r29) | `~/dev/env/android-sdk/ndk/29.0.14206865` | zip oficial `android-ndk-r29-linux.zip` (783.549.481 bytes), descompactado; `source.properties` confirma `Pkg.Revision = 29.0.14206865` |
| Android SDK | platform `android-36`, build-tools `36.0.0`, platform-tools (adb 1.0.41), cmdline-tools 13114758 | `~/dev/env/android-sdk/` | zips oficiais descompactados (ver §5: o `sdkmanager` não funciona atrás do proxy desta VM) |
| CMake | 3.28.3 | `/usr/bin/cmake` | já estava na VM (Ubuntu 24.04) |
| Ninja | 1.11.1 | `/usr/bin/ninja` | `apt-get install -y ninja-build` (azure.archive.ubuntu.com, via proxy); **a VM perde pacotes apt a cada reinício** — o `.deb` está guardado em `~/workspace/idroid-pf3/tools/ninja-build_1.11.1-2_amd64.deb` (sha256 `6a17f76a0f75586f1292f6c61a9b07fd0dec963baf6a102b17673f601c6b323a`); para reinstalar sem rede: `sudo dpkg -i ~/workspace/idroid-pf3/tools/ninja-build_1.11.1-2_amd64.deb`. O `scripts/build.sh` aborta com as instruções se o ninja sumir de novo |
| Clang do NDK | 21.0.0, target `aarch64-linux-android33` | dentro do NDK | parte do NDK |
| Go | **1.26.0** (`go1.26.0 linux/amd64`) | `~/dev/env/go` | tarball oficial `go1.26.0.linux-amd64.tar.gz`; exige o `go.mod` (`go 1.26.0`) |
| Rust | rustup 1.29.3; nightly `1.102.0-nightly (2026-12-09)` + target `aarch64-linux-android`; stable `1.100.1` | `~/.cargo` | `rustup` (sh.rustup.rs); o nightly datado exato do build da GPU vem do `rust-toolchain.toml` do `reims-vgpu` quando `scripts/gpu-sources.sh` rodar (ver §6) |
| JDK | OpenJDK 21.0.13.1 (`javac 21.0.13.1`) | `/usr/lib/jvm/java-21-openjdk-amd64` | `apt-get install openjdk-21-jdk-headless` |
| Python | 3.12.3, numpy 1.26.4 | sistema | já estava na VM; `fw/isa_census.py` roda com `python3` direto (o cabeçalho `uv` é opcional) |
| GNU aarch64 | gcc/as 13.3.0 | `/usr/bin/aarch64-linux-gnu-*` | já estava na VM; usado só para verificar encodings ARM64 (não faz parte do build) |

Variáveis de ambiente para uma sessão de build:

```sh
export ANDROID_HOME=$HOME/dev/env/android-sdk
export PATH=$HOME/dev/env/go/bin:$HOME/.cargo/bin:$PATH
# /tmp é um tmpfs de 512 MB nesta VM e o build Go (cgo) estoura ele:
# sem isto, build-fwprep.sh falha com "no space left on device".
export TMPDIR=$HOME/dev/env/tmp GOCACHE=$HOME/dev/env/gocache
```

O `scripts/build.sh` e o `scripts/build-fwprep.sh` acham o NDK no caminho
padrão (`$HOME/dev/env/android-sdk/ndk/29.0.14206865`, ou `$ANDROID_NDK`).
O `scripts/build-apk.sh` acha o SDK em `$ANDROID_HOME`
(ou `$HOME/dev/env/android-sdk`).

## 2. Build do ikernel (Passo 1)

```sh
scripts/build.sh        # -> build/android/ikernel
```

Verificado do zero (com `rm -rf build/android` antes): **sucesso, 46 s**.
O binário é `ELF 64-bit LSB executable, ARM aarch64, statically linked`
(`file` + `llvm-readelf`: `ELF64`, `EXEC`, `AArch64`), 8.816.400 bytes,
`ANDROID_PLATFORM=android-33`, `arm64-v8a`, C++20, link estático (`-static`).

Warnings do build de base (5, todos pré-existentes no upstream, nenhum novo):

| Onde | Warning |
|---|---|
| `kernel/loader.cpp:673` | `ignoring return value of getrandom` (`-Wunused-result`) |
| `kernel/mach.cpp:31,32,36,37` | `unused variable KERN_INVALID_ADDRESS`, `KERN_NO_SPACE`, `MACH_SEND_INVALID_DEST`, `MACH_RCV_TIMED_OUT` (`-Wunused-const-variable`) |

Qualquer warning novo em outro arquivo/linha depois de uma mudança é
regressão de build e deve ser reportado, não ignorado.

### Validação da branch `pf3/kernel` (Duda)

Os 3 commits da Duda (`b9f4d87` pidfd, `ec418fa` prctl log-once, `66c1de8`
comentário em `vm.cpp`) foram compilados no worktree dela
(`~/workspace/idroid-pf3/work-kernel/`, branch `pf3/kernel`):
**sucesso, 39 s**, binário `aarch64` estático (8.821.272 bytes), **os mesmos
5 warnings** — nenhum warning novo. O código dela já foi revisado e aceito
pelo coordenador; aqui só foi validada a compilação.

## 3. Build do fwprep (Passo 2)

```sh
scripts/build-fwprep.sh            # host + Android; -> build/host/fwprep, build/android/fwprep
scripts/build-fwprep.sh host       # só o daqui (o que o `cache` usa no computador)
scripts/build-fwprep.sh android    # só o do app (libfwprep.so)
```

Verificado: **sucesso nos dois alvos**. O binário Android é
`ELF 64-bit LSB pie executable, ARM aarch64, dynamically linked, interpreter
/system/bin/linker64` (6.907.472 bytes); o host é um ELF x86-64
(10.872.696 bytes). `go vet ./...` limpo e `go test ./...` passando
(`ok idroid/tools/fwprep`).

O `fwprep` host roda e mostra o uso (`fwprep cache [-from SRC | -patch-only]
DIR`, `fwprep registry`, `fwprep data`, ...).

**Validação pendente — firmware.** Preparar um cache de verdade
(`build/host/fwprep cache -from CACHE_DIR work/cache/24B156`) e aplicar
patches novos (`fwprep cache -patch-only`) precisa do dyld shared cache do
IPSW iOS 27.2.1 (24B156) para iPhone14,7. O IPSW está baixando para
`work/fw/iPhone14,7_27.2.1_24B156_Restore.ipsw` (URL da Apple via
api.ipsw.me; download com `curl -C -` para poder retomar) — quando terminar,
extrair o cache para `work/fw/24B156-iPhone14,7/` (layout do README) e rodar
o `cache` + `-patch-only`. Sem o IPSW, esta validação não pode ser feita.

## 4. Testes (Passo 3)

### 4.1 Harness da reescrita ISA — roda no host, sem celular

```sh
scripts/test-isa-rewrite.sh        # -> build/host/isa_rewrite_test
```

Verificado: **47 casos, 47 passed, 0 failed.** O teste alimenta encodings
ARM64 conhecidos no reescritor e verifica a palavra de saída:

- PAC/AUT/XPAC → NOP (`0xD503201F`); PACGA → EOR (mesmos Rd/Rn/Rm);
  BRAA/BLRAA/RETAA (+Z) → BR/BLR/RET (mesmo registrador alvo);
  LDRAA/LDRAB → LDR quando o offset cabe (não-negativo), stub quando negativo;
  FJCVTZS → stub (multi-instrução, tem que ser bit-exato);
  hint PAC, LDAPR, LSE (CAS/LDADD), `svc #0x80` e instruções comuns passam
  intactas; `mrs tpidrro_el0` → `mov xd, x18` (igual ao `fwprep`).
- Cada palavra de entrada e de saída foi verificada com o montador real
  (`aarch64-linux-gnu-as -march=armv8.3-a`); as máscaras/valores são os de
  `fw/isa_census.py`.

**Achado registrado pelo teste:** a tabela do `fw/isa_census.py` **não cobre
o XPAC** — a máscara `0xFFFFC000 / 0xDAC10000` não casa com `xpaci`/`xpacd`
(bit 14 ligado; elas casam com `0xDAC14000`). Um reescritor construído só da
tabela do census deixaria todo XPAC sem reescrever e o Kryo 585 daria SIGILL
nele. O teste fixa essa lacuna (`census misses xpac`) e exige que o
reescritor trate o XPAC mesmo assim. O reescritor sob teste hoje é a
referência em `tests/host/isa_rewrite_ref.h` (só para o harness); quando o
reescritor de produção da equipe ISA chegar em `tools/fwprep`, o teste passa
a usá-lo — os vetores são o contrato.

### 4.2 O que NÃO roda nesta VM (precisa de aparelho ou de Mac)

- `scripts/test-host.sh` (locktest): compila para Android, mas roda **no
  aparelho** via adb. Sem aparelho, não validado.
- `scripts/test-guest.sh`, `scripts/test-audio.sh`, `scripts/test-gpu.sh`:
  programas guest e testes gráficos; precisam do aparelho **com firmware**
  e, para compilar, do iOS SDK.
- `scripts/build-guest.sh`, `scripts/build-audio.sh`,
  `scripts/build-installer.sh`: precisam de `xcrun` + iOS SDK (**macOS**).
  Nesta VM Linux eles não rodam; o `build-apk.sh` degrada com avisos (ver §5).
- Testes ARM64 em código JIT: a equipe ISA define os casos; o harness acima
  cobre o código estático. JIT no aparelho ainda não existe.

Regra da equipe: **suíte completa antes de qualquer veredito de
"funcionando"** — enquanto os testes de aparelho não rodarem, nada aqui é
veredito, só build verificado.

## 5. Empacotamento (Passo 5 — processo validado, pacote de teste)

```sh
scripts/build-apk.sh        # -> build/apk/idroid.apk
```

Verificado do zero (2026-12-10, Otto, base `00723eb`): **sucesso, 44 s**
(depois do ikernel). O APK de teste (`dev.idroid.panel`, minSdk 26,
targetSdk 33, **19.928.819 bytes**) está assinado (`apksigner verify`:
v2+v3 OK, 1 signer) e `aapt2 dump badging` confirma o pacote. Rebuild em
2026-12-10 20:09 com Go no PATH (fwprep incluído) e com o installd +
áudio extraídos da release v0.3 do upstream (ver abaixo): **19.945.530
bytes**, assinado (v2+v3 OK, 1 signer), com
`assets/installer/idroid-installd` e `assets/audio/iDroidAudio.driver/`
dentro — o SHA256 do installd dentro do APK é idêntico ao do binário
extraído.

Rebuild no rebase para a v0.3 (2026-12-10 20:37, branch `pf3r/build`,
commit `34aef90`): **20.146.649 bytes**, versão `0.3-6-g34aef90`
(versionCode **139**), assinado (v2+v3 OK, 1 signer) com a mesma chave
do APK do merge seco — `build/debug.keystore` copiado de
`work-merge-dry/build/` (certificado SHA-256
`0ac15ce6ae591acdf9fbea0f732b5d111641b8fab437d438aeb8402288ef44f5`),
para instalar por cima do APK atual (versionCode 134) sem reinstalar o
firmware (ver "Atualização por cima" abaixo). SHA256 do APK:
`2c9fc8a85c4109431917f4aa17c1a3bf5bf5efdd39667f617c312c26efac8f24`.
O ikernel foi rebuildado da árvore v0.3 (31/31 passos, 1 warning
pré-existente do upstream em `kernel/loader.cpp:673`) e o fwprep
rebuildado pelo próprio `build-apk.sh` (Go no PATH). Conteúdo conferido
com `unzip -l` (SHA256 do installd e do dns dentro do APK idênticos aos
dos binários extraídos):

| No APK | De onde | Tamanho |
|---|---|---|
| `lib/arm64-v8a/libikernel.so` | `scripts/build.sh` (árvore v0.3 `ae57c0a`) | 9.016.912 |
| `libidroidpanel.so`, `libidroidrelay.so` | `app/jni/display.c`, `tools/display-relay.c` | 17.688 / 8.304 |
| `libgpuhost.so` | `build/gpu/host/bin/gpu-host` (equipe GPU), com `llvm-strip` | 391.432 |
| `libreims_vgpu.so` | `build/gpu/host/lib/libreims_vgpu.so` (equipe GPU), com `llvm-strip` (de 160.942.128) | 20.524.144 |
| `libreims_vgpu_compile.so` | `build/gpu/host/bin/reims-vgpu-compile`, com `llvm-strip` | 1.647.056 |
| `libvulkan_freedreno.so` | `build/gpu/turnip/` — Turnip-Z A650-patched (equipe GPU) | 14.712.552 |
| `libadrenotools.so`, `libhook_impl.so`, `libmain_hook.so` | `build/gpu/adrenotools/` (equipe GPU) | 862.560 / 1.887.792 / 8.424 |
| `libfwprep.so` | `scripts/build-fwprep.sh android` (v0.3) | 7.649.616 |
| `classes.dex` | `app/src/` (v0.3) | 148.468 |
| `assets/daemons/idroid-installd` | extraído da release v0.3 do upstream (ver abaixo) | 73.616 |
| `assets/daemons/idroid-dns` | extraído da release v0.3 do upstream (ver abaixo) | 52.576 |
| `assets/audio/iDroidAudio.driver/iDroidAudio` (+ `Info.plist`) | extraído da release v0.3 do upstream (ver abaixo) | 87.168 (+ 1.042) |

### Atualização por cima (requisito do usuário, 2026-12-10 17:35)

O usuário está instalando o firmware agora pelo APK do merge seco
(`0.2-71-g35391db`, versionCode 134). O APK v0.3-pf3 tem que instalar
**por cima** do atual, mantendo sistema e firmware — sem baixar os 11 GB
de novo e sem reinstalar tudo. Duas condições, ambas verificadas neste
build:

- **Mesma chave de assinatura.** Cada worktree gera seu próprio
  `build/debug.keystore`; o APK atual foi assinado com o de
  `work-merge-dry/build/` (certificado SHA-256 `0ac15ce6...`, conferido
  com `apksigner`) e o keystore de `work-build/build/` é **diferente**.
  Antes de buildar, o keystore do `work-merge-dry` foi copiado para o
  `build/` deste worktree, e o `apksigner verify --print-certs` do APK
  final confirma o certificado `0ac15ce6...`. Com outra chave, o Android
  recusa instalar por cima. Esse keystore virou a chave de lançamento do
  usuário — preserve-o (está em `build/`, fora do git, como os demais
  artefatos). Atenção: o CI assinaria com outra chave sem o secret
  `ANDROID_KEYSTORE` (decisão pendente do usuário).
- **versionCode maior que 134.** O `build-apk.sh` tira o versionCode de
  `git rev-list --count HEAD`: 139 nesta árvore rebaseada. A base
  `ae57c0a` sozinha tem 133 — menos que 134; só passa porque os commits
  PF3 sentam por cima. Conferir o número antes de cada APK final; se um
  dia ficar ≤ 134, não inventar um número — reportar.

O `build-apk.sh` não mexe em nada disso: mesmo pacote
(`dev.idroid.panel`), mesmo fluxo de assinatura, versionCode por
contagem de commits. A compatibilidade do sistema já preparado fica com
as equipes Kernel (Nilo) e Painel (Mara).

O `build-apk.sh` empacota cada parte **só se ela existir**, com um aviso
próprio quando falta (antes, o bloco da GPU era tudo-ou-nada: sem o bundle
do Metal, o host, a biblioteca e o Turnip ficavam todos de fora). O que
mudou no script (branch `pf3r/build`):

- Bloco do host da GPU separado do bundle: o host (`gpu-host`,
  `libreims_vgpu.so`, `reims-vgpu-compile`) é empacotado quando existe,
  mesmo sem o bundle; o bundle vai para `assets/gpu` só quando existe.
- Bloco do Turnip (mesmo contrato da equipe Painel): `build/gpu/turnip/*.so`
  como biblioteca nativa do pacote.
- Bloco do libadrenotools (novo): `build/gpu/adrenotools/*.so` como
  bibliotecas nativas, extraídas ao lado do host na instalação — sem elas o
  host não carrega o Turnip embutido.

A biblioteca empacotada foi conferida: o `libreims_vgpu.so` com strip
mantém o caminho do Turnip (`adrenotools_open_libvulkan`,
`IDROID_TURNIP_DIR`, `libvulkan_freedreno.so` presentes nas strings) —
o strip tira só os símbolos de debug, não o código. Os binários da GPU
empacotados são os mesmos validados no aparelho pela equipe GPU (harness
exit 0, "Turnip Adreno (TM) 650, Vulkan 1.3").

Os artefatos da GPU entram no `build/gpu/` deste worktree como saídas de
build (fora do git, `/build/` no `.gitignore`): copiar de
`~/workspace/idroid-pf3/work-gpu/build/gpu/` (`host/`, `turnip/`,
`adrenotools/`) antes de rodar o `build-apk.sh`. O `build-apk.sh` avisa
quando cada parte falta, então o processo roda também sem elas (APK menor,
só CPU).

Falta, com o motivo (aviso do próprio `build-apk.sh`):

- `no build/gpu/bundle: the Metal bundle needs the iOS SDK (macOS)` —
  `reims-graphics.bundle` (lado iOS do Metal) só compila com `xcrun` no
  Mac; sem ele o app não tem o lado guest da GPU. **O PF3 precisa dele
  sim** (corrigido 2026-12-11): sem o bundle o guest só tem o renderer de
  software e o `SBRendererService` aborta — `NeutrinoCore: Software
  renderer is unsupported` — e a tela fica preta. O bundle veio do APK
  oficial v0.3 (ver "Binários guest extraídos" abaixo); a CI do fork fica
  para depois, para o binário canônico.

### Binários guest extraídos da release v0.3 do upstream (sem Mac)

O `build-apk.sh` empacota `build/guest-installer/idroid-installd` e
`build/guest-dns/idroid-dns` em `assets/daemons/` e
`build/guest-audio/iDroidAudio.driver/` em `assets/audio/` quando os
arquivos existem — só avisa quando faltam. O layout `assets/daemons/` veio
do upstream v0.3 no rebase (`pf3r/build`, 2026-12-10): é o que o
`GuestFiles.java` da v0.3 lê (`assets/daemons/` → `/usr/libexec`, com
registro dos jobs via `fwprep job`). O que faltava era obtê-los
sem Mac. Decisão do usuário (2026-12-10 ~17:04): extrair os binários
prontos do APK oficial do upstream, opção 1 de
`~/workspace/idroid-pf3/research/installd-solucoes.md` (a CI do fork fica
para depois, para o binário canônico).

Origem (para não virar caixa-preta):

- Release: **tiann/iDroid v0.3** ("iDroid 0.3", publicada 2026-12-10T12:41:22Z).
- Download: https://github.com/tiann/iDroid/releases/download/v0.3/iDroid-v0.3.apk
- APK: 16.996.898 bytes, SHA256
  `e8e0abcc40bfe0822dad0cde993fae8ec86a0676eb906d167b61eb92451100e8`.
- Extraídos com `unzip -p` e colocados em `build/` (fora do git,
  `/build/` no `.gitignore`, como os artefatos da GPU):
  - `build/guest-installer/idroid-installd` — 73.616 bytes, SHA256
    `1568ca7fa0b8b7a5000bb800ae957e4c88fbce9ee8611f0d1d6dc9cb0e026b2b`
  - `build/guest-audio/iDroidAudio.driver/iDroidAudio` — 87.168 bytes, SHA256
    `44eaa839f4fee37f053877ff3a0242327881cc58919b953dbe3831409377b88d`
    (+ `Info.plist`, 1.042 bytes, do mesmo `.driver`).
  - `build/guest-dns/idroid-dns` — 52.576 bytes, SHA256
    `176455b3b2f3f80bade6f4853a65769f9136ad7c4a6ce85d354bd978f5f60f1d`
    (extraído no rebase para a v0.3, 2026-12-10; ver abaixo).
  - `build/gpu/bundle/reims-graphics.bundle/` — o driver Metal guest
    (reims-vgpu, `RgfxMetalDevice`), 2.470.156 bytes no total, do mesmo APK
    oficial v0.3 (extraído 2026-12-11, depois do abort do
    `SBRendererService` sem ele): `reims-graphics` (Mach-O 64-bit arm64e,
    2.467.248 bytes, SHA256
    `d5e2113e3d1a1b47d408c1ee769d2ddb88b6469e9a925eed207b08eb79e29aa9`),
    `Info.plist` (888 bytes) e `wire-version-3` (o host fala wire 3).
    O `build-apk.sh` o empacota em `assets/gpu/` e o `Gpu.java` o instala
    em `/System/Library/Extensions/reims-graphics.bundle` a cada boot.

Verificação do que foi extraído (`file` + `llvm-objdump --macho` do NDK):

- `idroid-installd`: **Mach-O 64-bit arm64e** executável (não é `.so`
  Android), plataforma iOS, SDK 27.2, minos 27.0 — exatamente as flags do
  `scripts/build-installer.sh` (`-arch arm64e -miphoneos-version-min=27.0`).
  Liga Foundation + libobjc + libSystem.B. As strings confirmam o daemon:
  `MobileContainerManager`, `LSApplicationWorkspace`,
  `/private/var/mobile/Media/iDroidInbox`,
  `com.apple.springboard.finishedstartup`.
- `iDroidAudio`: **Mach-O 64-bit arm64e** bundle, mesmo SDK.

Layout unificado com o upstream: depois do rebase para a v0.3 o PF3 usa
o mesmo `assets/daemons/` do upstream (antes, na base `00723eb`, o
`GuestFiles.java` lia `assets/installer/`). Os binários extraídos vão
para `build/guest-installer/` e `build/guest-dns/` e o `build-apk.sh` os
coloca em `assets/daemons/`; o áudio continua em
`build/guest-audio/` → `assets/audio/`. O fonte do installd é idêntico
ao nosso (a pesquisa conferiu: `git log origin/main -- guest/installer/`
só tem os commits da base), então o binário da v0.3 é o mesmo que o nosso
fonte produziria.

DNS extraído no rebase (2026-12-10): `assets/daemons/idroid-dns`
(52.576 bytes, Mach-O arm64e, SHA256
`176455b3b2f3f80bade6f4853a65769f9136ad7c4a6ce85d354bd978f5f60f1d`)
é o daemon de DNS que o upstream adicionou na v0.3 (`guest/dns/idroid-dns.c`,
internet no iOS) — o PF3 na base `00723eb` não tinha fonte dele em `guest/`
nem consumidor no app, então não foi empacotado. No rebase a fonte veio
junto (`guest/dns/`), o `build-apk.sh` já o empacota de
`build/guest-dns/idroid-dns` (onde o `scripts/build-dns.sh` do upstream
o coloca quando compilado no Mac, e onde o `scripts/install-dns.sh` o
busca), e o `GuestFiles.java` da v0.3 o instala em `/usr/libexec` e
registra o job `dev.idroid.dns` via `fwprep job`. Verificação do extraído
(`file` + `llvm-objdump --macho` do NDK): **Mach-O 64-bit arm64e**,
plataforma iOS, SDK 27.2, minos 27.0, só `libSystem.B.dylib` — o mesmo
perfil do installd. Sem ele, o iOS fica sem DNS (e sem internet); com
ele, o app passa a ter o que precisa para a rede — validação no aparelho
pendente (primeiro boot).

**Não é o APK final e não foi testado instalável** — o `adb` caiu ~17:14
e não voltou (nada foi testado no aparelho a partir do merge seco);
este APK aqui é só da branch Build rebaseada (`pf3r/build`): o ikernel,
o app e o fwprep são os do upstream v0.3 (sem os fixes da Duda, sem o
`panelshm.c` e sem o `Gpu.java` com Turnip da Mara, sem o scan paralelo
e sem o cursor com limites do Nilo — os rebases das outras equipes
ainda não entraram). O APK final só existe depois da integração juntar
as 5 branches rebaseadas — o que este passo entrega é o **processo** e
um APK que já instala por cima do atual (ver "Atualização por cima"
acima): com as branches juntadas, remontar o APK leva minutos.

## 6. Depuração (Passo 6 — fluxo documentado, validação ao vivo pendente)

Fluxo lido dos scripts (`scripts/device.sh`, `scripts/boot.sh`,
`scripts/run.sh`); **não executado — não há aparelho**.

- Boot de desenvolvimento (sem o app): `scripts/boot.sh [--log trap,missing]`
  empurra `build/android/ikernel` para `/data/local/tmp/idroid/ikernel` e
  roda `/sbin/launchd` sob ele. Log: `/data/local/tmp/idroid/boot.log`
  (`adb shell tail -f /data/local/tmp/idroid/boot.log`).
- Tela: `tools/panel.py` depois de `adb forward tcp:27042 tcp:27042`
  (áudio: porta 27043, `tools/panel.py listen`).
- Um programa guest só: `scripts/run.sh [--log trap,missing]
  /usr/local/bin/hello` (precisa de `build-guest.sh` antes).
- Alvo app: `IDROID_TARGET=app` usa o diretório do app
  (`/data/user/0/dev.idroid.panel/files`); o ikernel é a biblioteca nativa
  do pacote; logs do app via `adb logcat` (o app é debuggável, `run-as`
  funciona).
- Parar tudo: `scripts/boot.sh stop` ou `dkill` (em `device.sh`).
- `ANDROID_SERIAL` escolhe o aparelho (padrão `emulator-5554`).

## 7. O que cada script de build faz

| Script | Saída | Precisa de |
|---|---|---|
| `scripts/build.sh` | `build/android/ikernel` | NDK 29, CMake, Ninja |
| `scripts/build-fwprep.sh [android\|host]` | `build/android/fwprep`, `build/host/fwprep` | Go 1.26 (+ NDK p/ Android) |
| `scripts/test-isa-rewrite.sh` | `build/host/isa_rewrite_test` (roda) | compilador C++ do host |
| `scripts/build-apk.sh` | `build/apk/idroid.apk` | JDK, SDK (platform 36 + build-tools), ikernel, fwprep |
| `scripts/build-gpu.sh [lib\|bundle\|host\|record]` | `build/gpu/...` | Rust nightly, fontes GPU (`gpu-sources.sh`), iOS SDK p/ `bundle` |
| `scripts/build-guest.sh`, `build-audio.sh`, `build-installer.sh`, `build-dns.sh` | `build/guest/`, `build/guest-audio/`, `build/guest-installer/`, `build/guest-dns/` | **macOS + iOS SDK** (não rodam aqui; na falta deles, os binários são extraídos do APK oficial v0.3 — ver §5) |

## 8. Diferenças do PF3 em relação ao upstream

O que o PF3 muda (plano; o código destas mudanças é das outras equipes e
ainda não está nesta árvore — a base aqui é o upstream v0.3 `ae57c0a`):

- **Emulação ISA** (equipe ISA): reescrita estática no `fwprep` + fallback
  por SIGILL para o JIT. Classes em `fw/isa_census.py:24-44` e
  `RELATORIO-FASE1.md` §4. O harness da §4.1 é o contrato de teste.
- **Backport para o kernel 4.19** (equipe Kernel): `pidfd_getfd` (5.6) com
  fallback via `/proc` e prctl de PAuth com falha suave. Validado aqui só a
  compilação da branch `pf3/kernel` (ver §2).
- **Turnip embutido** (equipe GPU): driver Mesa Turnip dentro do app, sem
  root e sem formatar, para o metal2vulkan ter Vulkan 1.3 no Adreno 650.
  O driver stock (Vulkan 1.1.128) é recusado pelo runtime.
- **Painel adaptado** (equipe Painel): travas de CPU/kernel/espaço do
  `Setup.java` relaxadas para o POCO F3.

## 9. Problemas encontrados e contornados

- **`sdkmanager` não funciona atrás do proxy desta VM**: falha com
  `java.util.NoSuchElementException` em `HttpURLConnection.doTunneling`
  (mesmo com as propriedades `-Dhttps.proxyHost/Port/User/Password`).
  Contorno: baixar os zips com `curl` (o proxy funciona para ele) e
  descompactar na mão — platform (`platform-36_r02.zip` →
  `platforms/android-36/`), build-tools (`build-tools_r36_linux.zip`; o zip
  traz o diretório `android-16`, renomear para `build-tools/36.0.0`),
  platform-tools (`platform-tools-latest-linux.zip`), cmdline-tools
  (`commandlinetools-linux-13114758_latest.zip` → `cmdline-tools/latest/`).
  URLs exatas em `https://dl.google.com/android/repository/repository2-1.xml`.
- **`/tmp` é tmpfs de 512 MB**: o build Go com cgo falha com
  `no space left on device` em `$WORK`. Contorno: `TMPDIR` e `GOCACHE`
  apontando para `~/dev/env/` (ver §1). Isto vale para qualquer comando Go
  nesta VM, incluindo o `build-apk.sh` (que chama o `build-fwprep.sh`).
- **`fw/isa_census.py` não cobre o XPAC** (ver §4.1). Avisar a equipe ISA.
- **Ninja sumiu da VM (2026-12-10, issue #10 Passo 2)**: o `scripts/build.sh`
  travava porque o ninja não estava em `/usr/bin`, `/usr/local/bin` nem como
  módulo Python, e não havia `.deb` em cache. Resolvido reinstalando com
  `apt-get install -y ninja-build` (1.11.1-2, via proxy); o `.deb` foi
  guardado em `~/workspace/idroid-pf3/tools/` e o `build.sh` agora aborta com
  as instruções de reinstalação se o ninja sumir de novo (a VM perde pacotes
  apt a cada reinício). Build do ikernel refeito do zero após o fix:
  **sucesso, 29/29 passos, 8.816.400 bytes, os mesmos 5 warnings** de base.
- **Download do NDK duplicado**: dois downloads do mesmo zip correram em
  paralelo (um meu, um da Duda) — sem corrupção (arquivos diferentes), só
  banda dividida. O zip usado foi o meu, verificado pelo tamanho exato
  (783.549.481 bytes = `Content-Length`).
