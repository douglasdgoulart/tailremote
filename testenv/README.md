# testenv: o host X11 testado em várias distros, em Docker

Ambiente fechado para compilar e testar o host X11 do TailRemote em várias distribuições ao mesmo tempo, sem mexer no sistema de quem roda. Cada distro tem um container. O servidor gráfico é um Xvfb dentro do container: não precisa de monitor nem de sessão gráfica.

```sh
testenv/run.sh mint22              # uma distro
testenv/run-all.sh                 # todas, em paralelo (tabela PASS/FAIL no fim)
testenv/run-all.sh mint22 debian13 # só algumas
```

A saída fica em `testenv/out/<distro>/`: `build.log`, `ctest.log`, `smoke.txt` (tabela do smoke WebRTC), `deb/*.deb`, `install.log` e `result`.

## O que roda em cada distro

1. Compila do zero, a partir do código montado só para leitura.
2. `ctest` completo:
   - **`test_x11_units`**: lógica pura, sem servidor X (mapa de teclas DOM→evdev, `uri-list`→`x-special/gnome-copied-files`, alvo da soltura de arquivos).
   - **`test_x11_e2e`**: num Xvfb privado. Lista de monitores (XRandR); captura XShm, atualização por XDamage, quadros de assentamento e cursor desenhado; mouse, botões, rolagem, teclas e modificadores via XTest, mais `release_all`; área de transferência (escrita, leitura, outro dono via `xsel`, INCR de 3 MB nos dois sentidos, arquivos para o Nemo); alvo da soltura via EWMH.
   - **`test_x11_panel`**: a janela do Hub em X11. Fuzz com 3 sementes × 240 ações e uma sonda que confere se a interface foi desenhada e se a janela fecha com `WM_DELETE_WINDOW`.
   - **`test_x11_e2e [text]` e `[accents]`**: texto Unicode do teclado de tela; acentos com os layouts `us(altgr-intl)` e `br` usando teclas reais (AltGr, tecla morta), sem remapeamento.
   - **`test_x11_host_smoke`**: `tailremote up` real no Xvfb e o `tests/e2e/release_smoke.py` do upstream (Chrome headless): página, vídeo WebRTC H.264 decodificado na resolução nativa, DataChannel de entrada, CLI `status`, área de transferência ida e volta. Também roda o `pwa_installable.py` (o Chrome confirma que o visualizador é instalável) e o `soft_keyboard_e2e.py`: o Chrome simula o Gboard (composição por palavra com autocorreção), e uma janela X grava o que chegou ao host, que precisa ser exatamente `olá ação 123`, com a primeira letra em menos de 800 ms.
   - Os testes do upstream (`tailhttp`, `wol`, `proc` etc.).
3. A variante Wayland do upstream (`-DTAILREMOTE_BACKEND=wayland`) também precisa compilar.
4. Famílias Debian: gera o `.deb` com `packaging/x11/build-deb.sh`, que calcula as dependências com `dpkg-shlibdeps`, e o instala numa **imagem limpa da mesma distro**, sem ferramentas de build. Lá confere se o `apt` resolve as dependências, os arquivos instalados, o `.desktop`, o host servindo a página e a API, o Hub renderizando e a remoção.

## Distros

Estão em `testenv/distros.txt`:

| Nome | Imagem | Por quê |
|---|---|---|
| `mint22` | `linuxmintd/mint22.2-amd64` | a distro do usuário |
| `mint21` | `linuxmintd/mint21.3-amd64` | Mint anterior (base Ubuntu 22.04, toolchain mais antigo) |
| `lmde6` | `linuxmintd/lmde6-amd64` | Mint com base Debian |
| `ubuntu24` | `ubuntu:24.04` | base do Mint 22 sem os repositórios do Mint |
| `debian13` | `debian:trixie` | Debian atual |
| `fedora` | `fedora:latest` | fora da família Debian (sem `.deb`) |

## Capacidades que variam (teste pulado, não falso positivo)

Como no kubik, o que depende de algo ausente sai do ctest como **Skipped** (código 77), não como "Passed":

| Falta | Efeito |
|---|---|
| GPU no host | Sem codificador H.264: o smoke WebRTC é pulado. O `run.sh` repassa `/dev/dri/renderD*` ao container (`--device`, só uso do dispositivo) |
| Chromium nativo | O Ubuntu só tem o stub do snap: o smoke WebRTC é pulado lá |
| Servidor PipeWire | Não existe nos containers: a verificação de áudio do smoke sai como SKIP |
| cairo/pango | O teste do Hub é pulado |

## Por que cada ajuste existe

| Ajuste | Motivo |
|---|---|
| `TR_CHROME_NO_SANDBOX=1` nas imagens | Containers sem user namespaces não rodam o sandbox do Chrome. É uma opção explícita do `release_smoke.py`, desligada fora daqui |
| Xvfb 800×450 no smoke | O Chrome headless oferece H.264 nível 3.1, que a 60 fps comporta 800×450. Assim o teste exige o quadro na resolução nativa da tela |
| `libva-drm2` + `intel-media-va-driver` | O codificador carrega `libva-drm.so.2` em tempo de execução. Sem ela, `encoder=none` |
| RPM Fusion na imagem do Fedora | Os drivers VA do Fedora vêm sem codificação H.264. Habilitado só dentro da imagem |
| `apt-update-retry` | Os espelhos do Ubuntu às vezes estão no meio de uma sincronização (hash diferente). Tenta de novo em vez de quebrar o build |
| `xclip` nas imagens | O smoke lê e restaura a área de transferência do X11 com ele. O host em si não precisa de `xclip` |
