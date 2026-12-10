# Painel PF3 — o guia no POCO F3

O app Android (`dev.idroid.panel`) no porte para o POCO F3 (Snapdragon 870,
Kryo 585, ARMv8.2-A, Linux 4.19.157, 8 GB RAM). Base: `00723eb`.

## Passo 0 — O bloqueio, mapa exato

As três travas estão num só arquivo, `app/src/dev/idroid/panel/Setup.java`, e
o bloqueio em `app/src/dev/idroid/panel/SetupActivity.java`, método `device()`
(linhas 171–212):

| Trava | Onde é exigido | Onde é medido | No POCO F3 |
|---|---|---|---|
| CPU | `Setup.java:40` — `CPU_FEATURES = {"atomics", "lrcpc", "jscvt", "paca", "pacg"}` | `Setup.java:74-93` — `missingCpuFeatures()`, lê `Features` de `/proc/cpuinfo` | Faltam `jscvt, paca, pacg`. `atomics` e `lrcpc` estão presentes |
| Kernel | `Setup.java:99-108` — `kernelOk()`: `major > 5 \|\| (major == 5 && minor >= 13)` | `Setup.java:94-96` — `kernelRelease()` = `Os.uname().release` | `4.19.157` → `false` |
| Armazenamento | `Setup.java:36` — `STORAGE_NEEDED = 50_000_000_000L` | `Setup.java:115-117` — `freeStorage()`, `StatFs` de `Kernel.home()` | 4,9 GB livres → `false` |

Como o bloqueio funciona (`SetupActivity.java:171-212`):

- Linha 177: `ok &= missing == null` (CPU).
- Linha 183: `ok &= kernel` (kernel).
- Linha 199: `ok &= storage` (espaço).
- Linhas 207–209: se `!ok`, só aparece o botão Retry quando CPU e kernel passam
  e só o espaço falta (`onlySpace`); senão aparece `"This device cannot run iOS."`
  (`device_unsupported`).
- Linha 211: `next.setEnabled(ok)` — o botão Next fica desativado.

Memória **não bloqueia**: `Setup.java:38`, `MEMORY_RECOMMENDED = 7L << 30`.
O POCO F3 tem 8 GB, acima do recomendado; abaixo disso seria só um aviso âmbar
(`SetupActivity.java:189-197`), nunca um bloqueio.

### Válvulas de escape já existentes

- `setup-ignore-space`: arquivo ao lado do root ignora a trava de espaço —
  `Setup.java:120-123` (`storageOk()`) e `FirmwareDownload.java:280` (o download
  por membro). Preservada.
- `setup-by-script`: `scripts/demo.sh:55` deixa o arquivo ao lado do root e o
  guia é pulado por completo — `Setup.java:55` (`needed()`).
- Firmware já instalado: `storageOk()` devolve `true` (`Setup.java:121`,
  via `Kernel.hasFirmware()`).

## O modo adaptado PF3

As checagens adaptadas vivem atrás de flags explícitas em `Setup.java`
(`PF3_ADAPTED`, `PF3_ISA_EMULATION`, `PF3_KERNEL_BACKPORT`). Com todas
desligadas, as checagens são as originais — nada foi removido silenciosamente.
Cada adaptação diz no código e na tela de qual equipe ela depende:

- **CPU** (equipe ISA): `jscvt`/`paca`/`pacg` ausentes são aceitos porque a
  emulação/tradução os cobre; `atomics` e `lrcpc` continuam exigidos. O guia
  mostra os recursos emulados em âmbar.
- **Kernel** (equipe Kernel): 4.19+ é aceito porque os fallbacks existem
  (`pidfd` via `/proc`, prctl de PAuth ignorado). O guia mostra em âmbar que a
  aprovação depende do backport.
- **Armazenamento** (equipe Painel): o pico de 50 GB continua sendo o valor
  recomendado, mas o piso para começar é medido do código real (ver abaixo) e
  configurável; abaixo do recomendado o guia avisa e pede confirmação
  explícita do usuário, registrada nas preferências do app.

## Armazenamento: os números reais (medidos do código)

- Download do firmware (`FirmwareDownload.java:46`, `TOTAL`): 10.804.578.692 B
  (~10,8 GB) — DeviceTree 51 KB + cryptex 2,4 GB + System 8,4 GB.
- Instalação (`FirmwareInstall.java:30-36`, `TOTAL`): 23.939.728.689 B
  (~23,9 GB) escritos em `root.new` — System 14,5 GB + cryptex 7,6 GB +
  cache 1,5 GB + registry 10 MB + data 300 MB.
- Pico da instalação em-app: download (10,8 GB, ainda no aparelho) + `root.new`
  (23,9 GB) = 34.744.307.381 B (~34,7 GB) — é `STORAGE_INSTALL_PEAK`.
- Piso para começar (`STORAGE_MINIMUM`): o download inteiro + 256 MB
  (`FirmwareDownload.java:280` exige, por membro, `compressedSize - have +
  256 MB` livres) = 11.073.014.148 B (~11,1 GB). Abaixo disso nem o download
  termina.
- `STORAGE_NEEDED` (50 GB) continua sendo o recomendado: pico + margem.

Ou seja: com a confirmação, o guia deixa começar com ~11,1 GB livres, mas a
instalação só termina com ~34,7 GB livres no pico. No POCO F3 hoje há 4,9 GB
livres — abaixo até do piso. **Sem liberar espaço, nem a instalação começa.**
Isso é limpeza do Mateus, não código: ~6,2 GB para começar o download,
~29,8 GB para terminar a instalação em-app.

O piso pode ser reconfigurado sem mexer no código: um arquivo
`setup-storage-minimum` ao lado do root, com um número decimal de bytes
(ignorado se inválido). A válvula `setup-ignore-space` continua existindo.

## O que o usuário vê no guia no POCO F3

Depois das mudanças, com o app instalado no POCO F3 (HyperOS, Android 13,
kernel 4.19.157, 4,9 GB livres):

**Passo "This device"** — cabeçalho: "PF3 port: PAC and JSCVT are emulated,
Linux 4.19 is accepted with fallbacks, and the storage limit can be lowered.
See each check below."

- **Processor** — "!" âmbar: "64-bit ARM — jscvt, paca, pacg emulated by the
  PF3 port". Passa (atomics e lrcpc estão presentes; o resto é emulado).
- **Linux kernel** — "!" âmbar: "4.19.157, with the PF3 4.19 fallbacks (pidfd
  via /proc; PAuth off)". Passa.
- **Memory** — "✓" verde: "8 GB".
- **Free storage** — "✕" vermelho: "4.9 GB free: at least 11.1 GB are needed
  to start the download. Free some space, then check again." O botão Next
  continua desativado e só aparece "Check again" — com 4,9 GB nem o piso
  para começar é atingido. **O Mateus precisa liberar espaço**: ~6,2 GB para
  o download começar, ~29,8 GB para a instalação terminar em-app.
- Com espaço entre 11,1 GB e 50 GB: o item fica âmbar ("X free: 50.0 GB are
  needed for the full install. At least 11.1 GB are needed to start; the
  install itself needs 34.7 GB free at its peak, so free more room before it
  runs.") e aparece o botão "Continue with X free anyway". Ao tocar, o guia
  registra a aceitação e libera o Next — e o item passa a mostrar "(accepted:
  below the 50.0 GB for the full install — the install may run out of room)".
- Com 50 GB ou mais, ou com o firmware já instalado, ou com o arquivo
  `setup-ignore-space`: verde, como antes.

**Passo "Graphics"** — o probe arranca o gpu-host com o Turnip embutido
(`VK_ICD_FILENAMES` apontando para `files/gpu/vulkan.turnip.json`). Se o
host subir: "✓ The GPU can draw for iOS." mais a linha "The Turnip driver
(Mesa) is bundled with the app: the GPU runs on the embedded driver, not the
system's." Se recusar: âmbar, iOS desenha na CPU (o Turnip no HyperOS do
POCO F3 ainda precisa ser validado no aparelho — ver TURNIP-PLANO.md).

**Passo "Running in the background"** — como o POCO F3 está no Android 13,
o guia mostra primeiro o caminho do ADB ("On Android 13 most phones have no
switch for this..."), com os comandos para rodar no computador, e o aviso
âmbar da Xiaomi ("On Xiaomi, Redmi and POCO phones first turn on USB
debugging (Security settings)..."). Se o aparelho tiver o interruptor
"Disable child process restrictions" nas Developer options, o guia mostra
também essa opção. Para abrir as Developer options, o texto agora diz o
caminho da Xiaomi: About phone → tocar em "OS version" sete vezes →
Settings → Additional settings → Developer options.

**Passos seguintes** (firmware, first boot) — sem mudança de comportamento,
exceto que o passo do firmware também oferece o botão de confirmação de
espaço baixo quando há room para começar, para não haver beco sem saída.

## Validação (Passo 6 — parcial)

- Toolchain instalado aqui para validar (reutilizável pela equipe Build):
  `~/workspace/idroid-pf3/.tools/` — Temurin JDK 21 + Android SDK
  (platforms android-33 e android-36, build-tools 34.0.0 e 35.0.1).
  O sdkmanager não funciona atrás do proxy da VM (o HttpURLConnection do
  JDK quebra no CONNECT); os pacotes foram baixados com curl a partir de
  `repository2-1.xml` e descompactados na mão.
- O que passou (2026-12-10, `~/workspace/idroid-pf3/.tools/painel-validation/run.sh`
  — reproduz os passos de `scripts/build-apk.sh` até o dex):
  - aapt2 compile + link (res + manifest) — OK.
  - javac `--release 8` de todo o `app/src` + `R.java` — OK (só avisos de API
    depreciada, pré-existentes).
  - d8 `--min-api 26` — OK, `classes.dex` gerado (111 KB).
  - 35 testes de lógica pura de `Setup` na JVM — ALL PASS (Kryo 585, kernel
    4.19/5.13/6.1, pisos de armazenamento e a decisão de aceitar).
  - `build-apk.sh`: sintaxe OK; o bloco Turnip (linhas reais do script)
    empacota `libvulkan_freedreno.so` no `base.apk`.
  - Strings novas confirmadas no dex e no `resources.arsc`.
- Achado de toolchain: o d8 do build-tools **34.0.0** quebra com NPE em
  classes anônimas (`EnclosingMethod` sem método — ex.: `SetupActivity$1`,
  `DownloadService$1`) e quebra também no código base `00723eb`, sem as
  minhas mudanças. O d8 do build-tools **35.0.1** compila. O `build-apk.sh`
  pega o build-tools mais novo instalado, então numa máquina com 35+ funciona;
  só com 34, nem a base compila — a equipe Build deve fixar build-tools >= 35.
- O que falta (precisa de outras equipes / do Mateus):
  - APK final: `scripts/build-apk.sh` precisa de `build/android/ikernel`
    (equipes Kernel/Build), do NDK 29 e dos binários de fwprep/GPU.
  - No POCO F3: instalar o APK e ver o guia passar nas três checagens
    (CPU e kernel devem passar; armazenamento continua vermelho com 4,9 GB
    até o Mateus liberar espaço); probe do Turnip no aparelho.
