# GTA_VCS_RECOMP_PSP

[Read in English](README.md)

O **GTA_VCS_RECOMP_PSP** é um avanço do [VCSNative](https://github.com/senyarom/vcs-native), um projeto que recompila **Grand Theft Auto: Vice City Stories** (PSP) de forma estática (AOT) para um executável nativo em C++ usando o [PSPRecomp](https://github.com/jessicanataliagta/PSPRecomp).

Em vez de emular a CPU do PSP em tempo real, o jogo é traduzido para C++ na sua própria máquina a partir da sua ISO e compilado nativamente para **Windows (x64)**, **macOS (Apple Silicon `arm64`)** e **Linux (x86-64 / Steam Deck)**.

> [!IMPORTANT]
> Este repositório e suas releases **não** distribuem ISOs, `EBOOT` descriptografado, código C++ gerado do jogo nem executáveis já compilados com conteúdo do jogo. Você precisa fornecer a sua própria cópia legal.

## Prints do jogo em execução

| Windows DX12 — 1080p (`FPS 60.0`) | Rua da cidade — 1080p com texturas HD |
| --- | --- |
| ![GTA Vice City Stories rodando a 60.0 FPS](screenshots/gameplay-dx12-60fps.png) | ![Dirigindo em Vice City em 1080p com texturas HD](screenshots/gameplay-city-hd.png) |

| Menu gráfico Windows DX12 (`Opções → Gráficos`) | Painel SDL/Vulkan macOS / Linux (**F10**) |
| --- | --- |
| ![Menu gráfico Windows DX12 com FSR, DLSS e Geração de quadros](screenshots/graphics-settings-windows-dx12.png) | ![Painel F10 SDL/Vulkan usado no macOS e Linux](screenshots/graphics-settings-sdl.png) |

## ISOs compatíveis

Apenas estas duas revisões exatas do PSP são suportadas pelos manifestos de verificação:

| Região | Disc ID | Versão | Status |
| --- | --- | --- | --- |
| **EUA (USA)** | `ULUS10160` | `1.03` | Suportada |
| **Europa (PAL)** | `ULES00502` | `1.02` | Suportada (o cache de LOD exclusivo dos EUA é desativado automaticamente na partida sem travar o jogo) |

Você pode usar arquivos `.iso`, `.cso` ou uma pasta já extraída contendo `PSP_GAME/USRDIR` e `PARAM.SFO`.

## Recursos durante o jogo (menu F10)

Pressione **F10** durante a partida (ou **Esc** para voltar) para ajustar os gráficos ao vivo sem reiniciar:

- **Presets:** `Performance`, `Balanced` e `Native HD`.
- **Taxa de quadros e tela:** modos `30`, `60` ou FPS ilimitado, **contador de FPS** na tela, tela cheia sem bordas, resolução interna nativa da tela ou personalizada e ajuste de proporção.
- **Texturas e filtros:** filtro bilinear, mipmapping, filtragem linear/trilinear de mip, **anisotrópico 16×** e suporte opcional ao **pacote de texturas HD** (`textures/hdtextures/`).
- **Distância de visão (experimental):** sliders independentes de **Far clip** e **Model LOD** (`1x` = alcance original do PSP; valores maiores exigem mais CPU, GPU e RAM).
- **Correções de tempo:** patches para missões, armas e relógio para manter o jogo em velocidade real acima de 30 FPS.
- **Dados preservados:** configurações e saves ficam em `userdata/` (ou `SAVEDATA/` ao lado do executável) e são mantidos ao recompilar.

### Upscaling e Frame Generation (Windows)

Quando compilado com os SDKs opcionais abaixo, o menu gráfico exibe automaticamente os recursos suportados pela sua GPU:

| Recurso | Variável do SDK no CMake | Detalhes |
| --- | --- | --- |
| **NVIDIA DLSS** (Super Resolution / DLAA) | `VCS_DLSS_SDK_DIR` (DLSS SDK `310.9.16`) | Exige x64 MSVC Build Tools para compilar a bridge NGX (mesmo usando MinGW no jogo). Ajusta a resolução interna automaticamente: em desktop 1080p, **Quality** renderiza em `1280×720` → `1920×1080`, e **DLAA** (`DLSS=UltraQuality` no INI) renderiza em `1920×1080`. |
| **AMD FSR** (upscaler temporal) | `VCS_FSR_SDK_DIR` (`Kits/FidelityFX`, FSR SDK `2.4`) | Funciona nos backends Vulkan e DirectX 12 em GPUs compatíveis. |
| **Frame Generation (DLSS-FG / XeSS-FG)** | `VCS_XESS_SDK_DIR` (Intel XeSS SDK) / `nvngx_dlssg.dll` | Exclusivo do DirectX 12 (exige apresentação direta). Tenta **NVIDIA DLSS-FG** primeiro quando `nvngx_dlssg.dll` está presente e usa **Intel XeSS-FG** como alternativa. XeSS-FG pode ser combinado com DLSS ou FSR temporal. |

O CMake copia as DLLs necessárias junto ao executável. Ao colocar uma build DirectX 12 (`VCSNativeDX12.exe`) ao lado do `VCSLauncher.exe`, copie também as DLLs dos SDKs para a mesma pasta.

### Backend DirectX 12 e perfil 60 FPS no Windows

- **Compilar DX12 em vez de Vulkan:** configure com `-DVCS_WINDOWS_VULKAN_GE=OFF` e coloque o executável ao lado do `VCSLauncher.exe` como `VCSNativeDX12.exe`.
- **Perfil DX12 60 FPS (`Iniciar VCS DX12 60.cmd`):** coloque o binário Release em `build-eu-game/bin/Release/VCSNativeDX12-60.exe` junto das DLLs, `PSP_DATA`, `Textures` e `SAVEDATA`. Na primeira execução o script copia `config/VCSNative-DX12-60.ini` (1080p interno, 60 FPS, decodificação nativa de modelos na GPU, texturas HD, distância `6×` e frame generation desligado), compartilhando os saves.
- **Otimização das units quentes:** builds MinGW GCC Release DX12 aplicam `-O3` em 20 units AOT mais executadas (ajuste com `-DPSPRECOMP_HOT_GENERATED_OPT_LEVEL=3` ou `1`).
- **Pré-carregamento e reserva de texturas (DX12):** com ≥ 5 GiB de RAM livre na abertura, o DX12 pode pré-carregar até 1 GiB de arquivos de disco/áudio e manter até 1,5 GiB de texturas HD decodificadas em RAM, além de reservar recursos de textura (128 MiB–384 MiB). Variáveis de diagnóstico:
  - `PSPRECOMP_DX12_TEXTURE_RESERVE=0` — desativa a reserva inicial (mantém o heap pool)
  - `PSPRECOMP_DX12_TEXTURE_HEAP_POOL=0` — desativa reserva e heap pool
  - `PSPRECOMP_DX12_DISC_PRELOAD=0` — desativa pré-carregamento de disco/áudio
  - `PSPRECOMP_DX12_PRELOAD_HD=0` — desativa pré-carregamento de texturas HD
- **Medição de frame pacing:** use `Medir VCS DX12 60.cmd` e `tools/report_windows_frame_pacing.py` (com `PSPRECOMP_GUEST_CLOCK_DIAG=1` / `PSPRECOMP_FRAME_CPU_DIAG=1`). Janelas com `native_render=0` (DLSS, FSR ou FG ativos) omitem o FPS nativo do relatório.

## O que você encontra neste repositório

- **`runtime/`** — runtime leve de CPU, memória e execução do PSP.
- **`tools/recompiler/`** — analisador e gerador de código Allegrex → C++ (não é linkado no jogo).
- **`tools/import_game.py`** — automação que encontra a ISO, valida os checksums, descriptografa o `EBOOT.BIN` uma única vez com o PPSSPP, gera o código C++, compila, roda os testes e prepara a pasta `run/`.
- **`tools/import_data/`** — manifestos públicos de SHA-256 para `ULUS10160 1.03` e `ULES00502 1.02`.
- **`host/`** — janela, controles, áudio, saves e launcher do Windows (`VCSLauncher.exe`).
- **`graphics/`** — renderizadores Vulkan (com MoltenVK no macOS) e DirectX 12 (Windows), integração DLSS/FSR/XeSS, menu gráfico **F10**, distância de visão e texturas HD.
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

Para flags opcionais e solução de problemas, veja [SETUP_FROM_ISO.md](SETUP_FROM_ISO.md). Se quiser que uma IA faça o setup por você, copie o prompt em [AI_AGENT_SETUP_PROMPT.md](AI_AGENT_SETUP_PROMPT.md).

## Créditos

Projeto não oficial feito por fãs, sem vínculo com a Rockstar Games ou Take-Two Interactive. Baseado no [VCSNative](https://github.com/senyarom/vcs-native), [PSPRecomp](https://github.com/jessicanataliagta/PSPRecomp), [PPSSPP](https://www.ppsspp.org/) e nas bibliotecas e autores de texturas listados em [THIRD_PARTY.md](THIRD_PARTY.md) e [textures/hdtextures/SOURCES.md](textures/hdtextures/SOURCES.md).
