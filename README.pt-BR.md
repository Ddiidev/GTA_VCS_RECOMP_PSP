# GTA_VCS_RECOMP_PSP

[Read in English](README.md)

O **GTA_VCS_RECOMP_PSP** é um avanço do [VCSNative](https://github.com/senyarom/vcs-native), um projeto que recompila **Grand Theft Auto: Vice City Stories** (PSP) de forma estática (AOT) para um executável nativo em C++ usando o [PSPRecomp](https://github.com/jessicanataliagta/PSPRecomp).

Em vez de emular a CPU do PSP em tempo real, o jogo é traduzido para C++ na sua própria máquina a partir da sua ISO e compilado nativamente para **Windows (x64)**, **macOS (Apple Silicon `arm64`)** e **Linux (x86-64 / Steam Deck)**.

> [!IMPORTANT]
> Este repositório e suas releases **não** distribuem ISOs, `EBOOT` descriptografado, código C++ gerado do jogo nem executáveis já compilados com conteúdo do jogo. Você precisa fornecer a sua própria cópia legal.

## ISOs compatíveis

Apenas estas duas revisões exatas do PSP são suportadas pelos manifestos de verificação:

| Região | Disc ID | Versão | Status |
| --- | --- | --- | --- |
| **EUA (USA)** | `ULUS10160` | `1.03` | Suportada |
| **Europa (PAL)** | `ULES00502` | `1.02` | Suportada (o cache de LOD exclusivo dos EUA é desativado automaticamente na partida sem travar o jogo) |

Você pode usar arquivos `.iso`, `.cso` ou uma pasta já extraída contendo `PSP_GAME/USRDIR` e `PARAM.SFO`.

## O que você encontra neste repositório

- **`runtime/`** — runtime leve de CPU, memória e execução do PSP.
- **`tools/recompiler/`** — analisador e gerador de código Allegrex → C++ (não é linkado no jogo).
- **`tools/import_game.py`** — automação que encontra a ISO, valida os checksums, descriptografa o `EBOOT.BIN` uma única vez com o PPSSPP, gera o código C++, compila, roda os testes e prepara a pasta `run/`.
- **`tools/import_data/`** — manifestos públicos de SHA-256 para `ULUS10160 1.03` e `ULES00502 1.02`.
- **`host/`** — janela, controles, áudio, saves e launcher do Windows (`VCSLauncher.exe`).
- **`graphics/`** — renderizadores Vulkan (com MoltenVK no macOS) e DirectX 12 (Windows), menu gráfico **F10**, distância de visão e substituição de texturas HD.
- **`patches/`** — correções de tempo e missões para rodar em 30/60/ilimitado FPS.
- **`textures/hdtextures/`** — pacote opcional de texturas HD (com créditos em [SOURCES.md](textures/hdtextures/SOURCES.md)).
- **`SETUP_FROM_ISO.md`** — guia detalhado passo a passo.
- **`AI_AGENT_SETUP_PROMPT.md`** — prompt pronto para copiar e colar em qualquer Agent de IA fazer o setup por você.
- **`AGENTS.md`** — detalhes técnicos e regras do projeto para colaboradores e agentes de IA.
- **`.github/workflows/`** — Actions independentes e em paralelo para `windows-latest` (`x64`) e `macos-15` (Apple Silicon `arm64`).

## O que você precisa para usar o recomp

1. **Uma ISO/CSO compatível** (`ULUS10160 1.03` ou `ULES00502 1.02`) colocada dentro da pasta `ISO/` na raiz do projeto.
2. **PPSSPP** (usado uma única vez, em configuração temporária isolada, para descriptografar o `EBOOT.BIN`) — ou um ELF já descriptografado (`--decrypted-eboot`).
3. **Ferramentas de compilação do seu sistema**:
   - **Windows (x64):** CMake, Ninja, MinGW-w64 GCC (ou Clang), Python 3, 7-Zip e PPSSPP (`winget install --id PPSSPPTeam.PPSSPP -e`).
   - **macOS (Apple Silicon):** Xcode Command Line Tools e pacotes Homebrew (`llvm@21`, `cmake`, `ninja`, `pkgconf`, `python`, `sdl2-compat`, `ffmpeg`, `libpng`, `vulkan-headers`, `vulkan-loader`, `molten-vk`, `glslang` e `ppsspp-emulator`).
   - **Linux (Debian/Ubuntu):** `clang`, `cmake`, `ninja-build`, `pkg-config`, `python3`, `libarchive-tools`, `libsdl2-dev`, `libpng-dev`, bibliotecas dev do FFmpeg, `libvulkan-dev`, `glslang-tools` e PPSSPP.

## Como começar (rápido)

1. Coloque apenas uma ISO/CSO na pasta `ISO/` na raiz do repositório.
2. Execute o importador a partir da raiz:

```sh
# Windows
python tools/import_game.py

# macOS / Linux
python3 tools/import_game.py
```

3. Quando terminar, abra o jogo:
   - **Windows:** `run\VCSLauncher.exe` ou `python launch.py`
   - **macOS:** `Start VCS.command` ou `python3 launch.py`
   - **Linux:** `Start VCS.sh` ou `python3 launch.py`

Pressione **F10** dentro do jogo para abrir as opções gráficas. Suas configurações e saves ficam em `userdata/` e são preservados em recompilações futuras.

Para flags opcionais e solução de problemas, veja [SETUP_FROM_ISO.md](SETUP_FROM_ISO.md). Se quiser que uma IA faça o setup por você, copie o prompt em [AI_AGENT_SETUP_PROMPT.md](AI_AGENT_SETUP_PROMPT.md).

## Créditos

Projeto não oficial feito por fãs, sem vínculo com a Rockstar Games ou Take-Two Interactive. Baseado no [VCSNative](https://github.com/senyarom/vcs-native), [PSPRecomp](https://github.com/jessicanataliagta/PSPRecomp), [PPSSPP](https://www.ppsspp.org/) e nas bibliotecas e autores de texturas listados em [THIRD_PARTY.md](THIRD_PARTY.md) e [textures/hdtextures/SOURCES.md](textures/hdtextures/SOURCES.md).
