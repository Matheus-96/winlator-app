# Call of Cthulhu: Dark Corners of the Earth VR — standalone no Meta Quest 2

Joga **Call of Cthulhu: Dark Corners of the Earth** (GOG 1.0(A)) em VR **direto no Quest 2, sem PC**. É um fork do [Winlator](https://github.com/brunodev85/winlator) (Wine + Box64 + DXVK) que roda o jogo como app VR imersivo (OpenXR), junto com o [mod VR](https://github.com/Matheus-96/coc-dcote-vr-mod) (estéreo, controles, braços e armas nas mãos, roda de armas, legendas 3D, portas, corpo a corpo). Alvo de 36 fps com reprojeção.

## Instalar
1. **Jogo**: tenha o Call of Cthulhu DCotE da GOG (versão 1.0(A)) com o [HD Patch 1.3](https://github.com/BockwurstWilly/CoC-DCotE-HD-Patch/releases/tag/v1.3) instalado no PC e aberto uma vez.
2. **APK**: baixe o `.apk` da [última release](../../releases/latest) e instale no Quest por sideload (SideQuest ou Meta Quest Developer Hub; precisa do modo desenvolvedor). Se já tiver o Winlator oficial, desinstale-o antes (assinatura diferente; os dados dele são apagados).
3. **Pasta do jogo**: copie a pasta inteira do jogo (a que contém `Engine\CoCMainWin32.exe`) para `Download/CoC` do Quest, de modo que exista `Download/CoC/Engine/CoCMainWin32.exe`. Pode ser pelo cabo USB (Explorador de Arquivos) ou pelo gerenciador de arquivos do Quest. São alguns GB.
4. **Abrir**: no Quest, **Biblioteca → filtro → Fontes desconhecidas → "Call of Cthulhu VR"**. Aceite a permissão de armazenamento. Na primeira vez o app prepara tudo sozinho (instala o Wine, cria o contêiner, copia o mod, ajusta o jogo) e abre o jogo. Leva alguns minutos; nas próximas vezes entra direto.

Sair do jogo fecha o app. O segundo ícone, "Winlator (advanced)", abre o Winlator normal.

## Configurar
- A configuração do mod fica em `Download/CoC/Engine/scripts/cocvr.ini` (criada na primeira execução; atualizar o APK **não** a sobrescreve).
- **Mão da arma**: padrão `Hand=R` (destro). Para canhoto, troque para `Hand=L` na seção `[Arms]`.
- Demais opções (roda de armas, corte por distância `[Cull]`, vinheta etc.) estão comentadas no próprio `cocvr.ini`.
- O app grava o log do mod em `Engine/scripts/cocvr.log`.

## Observações
- Funciona **só** com o `CoCMainWin32.exe` da GOG 1.0(A) (2 961 408 bytes) e o HD Patch 1.3; outra versão é recusada com uma mensagem na tela.
- O jogo não está incluído. O APK é uma build de debug e não é assinado pela Meta nem pelo Google.
- Em cenas pesadas o jogo cai para 16–28 fps e a imagem pode "pular" ao girar a cabeça (CPU emulada).
- A lanterna com sombras (8d) do mod de PC não existe nesta versão.

## Apoie
Se curtiu, ajude a manter o projeto:

[![ko-fi](https://ko-fi.com/img/githubbutton_sm.svg)](https://ko-fi.com/R0A12CH5NW)

---

<p align="center">
	<img src="logo.png" width="376" height="128" alt="Winlator Logo" />
</p>

# Winlator

Winlator is an Android application that lets you to run Windows (x86_64) applications with Wine and Box86/Box64.<br>
This repository stores the latest updates for the Winlator app source.<br>
For more information and releases, please visit the main repository: https://github.com/brunodev85/winlator

# Credits and Third-party apps

- GLIBC Patches by [Termux Pacman](https://github.com/termux-pacman/glibc-packages)
- Wine ([winehq.org](https://www.winehq.org/))
- Box86/Box64 by [ptitseb](https://github.com/ptitSeb)
- Mesa (Turnip/Zink/VirGL) ([mesa3d.org](https://www.mesa3d.org))
- DXVK ([github.com/doitsujin/dxvk](https://github.com/doitsujin/dxvk))
- VKD3D ([gitlab.winehq.org/wine/vkd3d](https://gitlab.winehq.org/wine/vkd3d))
- CNC DDraw ([github.com/FunkyFr3sh/cnc-ddraw](https://github.com/FunkyFr3sh/cnc-ddraw))

Special thanks to all the developers involved in these projects.<br>
Thank you to all the people who believe in this project.