# Co-op no TOTKRecompAndroid: estudo e plano (12/12/2026)

Branch `coop` (local, nada enviado). Segue a orientação do co-op do BOTWRecompAndroid
(`BOTWRecomp/docs/ESTUDO-PORT-SAVAGEWIND-COOP-2026-11-27.md`, branch `coop`, em main desde a 0.6.0-beta).

## Decisões herdadas do BOTW (27/11/2026)

- Só **uma versão do jogo**: aqui a 1.4.3 (GAME_V_143), a única que o port roda.
- **Até 4 celulares, todos em sincronia** (o host repassa o mundo a todos os convidados, não só ao primeiro).
- **O mundo é do host (estilo Genshin)**: baús, santuários, torres, história, mapa, hora e clima vêm do host. O que é
  simulado ao vivo (inimigos, física) fica com o jogador mais perto, porque cada celular só carrega o mundo em volta do
  próprio Link.
- **Saves**: o convidado entra no mundo do host com o próprio Link (corações, vigor, itens, roupas) e, ao sair, fica com
  o que ganhou; o progresso do mundo fica no save do host.
- **Sem tela dividida.** Rede local ou hotspot primeiro; internet por código de convite (STUN, IPv6), **sem servidor
  nosso** (nada de lobby, relay ou matchmaking).

## O que muda em relação ao BOTW

1. **Não há mod pronto para portar.** O BOTW portou o SavageWind-Coop (MIT): 277 endereços de 1.9.0 já achados, o
   construtor do overlay, o protocolo. Para o TOTK não achei nada equivalente de código aberto: o "Tears of the Kingdom
   Online" (Kirbymimi) é fechado, distribuído pelo Discord dele; há relatos de um co-op do daurosk sobre uma
   recompilação para PC, sem código encontrado. **Todo endereço do lado do jogo é trabalho nosso**, na 1.4.3.
2. **Sem RTTI das classes do jogo.** O `main` 1.4.3 (descomprimido em `output/coop-re/main143.bin`, fora do git) tem
   RTTI só do SDK (`nn::hid::VibrationPlayer`...). Tem ~67 mil strings (`ActorBase`, `ActorInstanceHeap`,
   `ActorHolder`, nomes de módulos e de jobs, `Chm_*_Multi`...): servem de âncora, mas a maior parte sai de observar o
   jogo rodando.
3. **O TOTK roda só no modo nativo.** `hle_override` não age no modo nativo; os ganchos do co-op entram pela tabela
   `fixes[]` de `runtime/native.c` (uma instrução trocada por um desvio para C, com a palavra original conferida). É o
   mesmo mecanismo dos 60 fps e da resolução, já testado.
4. **Formatos novos.** O "Link do outro jogador" do BOTW é um ator novo (Dm_CoopLinkE) gerado no celular a partir dos
   arquivos do jogador (SARC/AAMP/BYML/RSTB). No TOTK os arquivos são Zstd (com os dicionários `ZsDic`), SARC, BYML v7,
   RESTBL, parâmetros `.bgyml`, animação ASB e IA AINB: o construtor do overlay teria de ser outro. Antes disso vale
   procurar um ator do próprio jogo que já seja um Link sem física (de cutscene), como o Dm_PlayerStole2 serviu de base
   no BOTW.
5. **Sem jogo de PC para jogar junto.** No BOTW o PC com Savage Wind Co-op servia de segundo aparelho nos testes. Aqui o
   segundo aparelho é outro celular (POCO + Note 12, pelas filas `POCO-FILA.md` / `MALI-FILA.md`) ou um bot de PC
   (`tools/coop_bot.c` do BOTW, a adaptar no P3).
6. **Mais pesado.** O TOTK já está no limite de memória (Tab A9+ morto ao carregar a Ilha do Céu; 4 GB em modo de pouca
   RAM). Cada Link a mais custa memória de ator e GPU: medir no P3 e limitar por aparelho.

## O que já reaproveitei do BOTW (feito nesta branch)

- **A rede inteira** (`runtime/coop_net.c/.h`, `coop_wire.inc`, `coop_stun.inc`, `coop_xfer.inc`,
  `coop_voice_wire.inc`, `coop_upnp.h`), de BOTWRecomp `origin/main` 6251c5cf (0.7.0-beta): salas na Wi-Fi, nomes
  únicos, até 4 jogadores em estrela no host, convites pela internet (STUN, IPv4/IPv6), código de resposta, transferência
  do mundo do host, validação de todo pacote recebido, SipHash pela senha da sala.
  Identidade própria do TOTK, para não cruzar com salas do BOTW na mesma rede: magics `TKC?` em vez de `SWC?`, convites
  `TOTK-...`, porta 47100 (salas) e 47101 (anúncios na LAN), variáveis `TOTK_COOP_*`. Os payloads do BOTW (flechas,
  Feras Divinas, Stasis...) e o modo PC vieram juntos e ficam parados; os do TOTK entram fase a fase, como no BOTW
  ("portar a unidade inteira e ligar por partes").
- **Testes**: `tools/test_coop_wire.c` + `tools/test_coop_net_units.c` (ASan/UBSan, no WSL):
  `wsl -d Ubuntu-26.04 -e bash -lc 'sh /mnt/d/Projetos/Jogos/Android/TOTKRecompAndroid/.claude/worktrees/coop/tools/test_coop_net_units.sh'`
  → 2415 verificações, 0 falhas; o convite sai como `TOTK-AEBAG-...`.
- **App**: `setMulticastLock` / `setWifiLock` na activity (ouvir anúncios de sala; Wi-Fi sem economia de energia
  durante a sala), permissão `CHANGE_WIFI_MULTICAST_STATE`, `plat_multicast_lock` / `plat_wifi_lock` em
  `runtime/platform/android.c`.
- **Gancho por quadro**: `rt_coop_frame` (`runtime/coop.c`) chamado de `fix_step_ratio` (0x70002daa54, o passo do
  controlador de quadros) na thread principal do jogo. Liga a rede pelas variáveis de ambiente, manda um estado vazio e,
  com `LARECOMP_COOP_PROBE=1`, registra uma vez por segundo quadros/s, thread e jogadores ouvidos. **Não rodou no
  celular ainda**: a primeira coisa a confirmar é que o gancho roda uma vez por quadro (≈30/s) e sempre na mesma thread.

Ainda não trazidos (por fase abaixo): `coop_session.c` / `coop_save.c` (o formato de save do TOTK é outro),
`ui/coop_menu.mm` + `ui/coop_draw.mm` (menu Multiplayer, nomes sobre as cabeças, setas no mapa), `tools/coop_bot.c`,
i18n.

## Plano por fases (TOTK)

| Fase | O quê | Dias | Teste |
|---|---|---|---|
| **P0** (em curso) | Gancho por quadro (feito, falta confirmar no celular). Achar na 1.4.3: o ator do jogador, posição e direção, a área atual (superfície / céu / Profundezas / santuário), a chamada que cria um ator por nome e a que o remove. Teste: um ator existente criado ao lado do Link e movido todo quadro. | 4–6 | Um celular. Iniciar, carregar, teleporte, reiniciar sem travar. |
| **P1** | Rede no jogo: estado de cada um 20×/s, boneco substituto (ator existente) onde o outro está. Menu Multiplayer (ImGui do BOTW), salas na LAN, convite, nomes. Parar de enviar em segundo plano. | 3–4 | POCO + Note 12 na mesma Wi-Fi, depois hotspot. Banda e latência. |
| **P2** | O Link do outro de verdade: ator de cutscene do jogo ou overlay gerado no celular (Zstd/SARC/BYML/RESTBL); animação pelo estado ASB; roupa, arma, escudo, arco, planador. | 10–15 | Andar, correr, planar, escalar, nadar, golpes, arco. Memória antes/depois. |
| **P3** | 3–4 jogadores, bot de PC (`coop_bot`), limite de Links desenhados por aparelho. | 3–4 | 2 celulares + bots. |
| **P4** | Hora e clima do host; inimigos (dono = o mais perto, dano por totais que só crescem, como no BOTW); ganchos nativos para a IA congelada dos inimigos copiados. | 8–12 | Um acampamento de Bokoblins a dois. |
| **P5** | Mundo: baús, flags (GameData por hash), santuários, torres, Raízes de Luz nas Profundezas, portas, interruptores, história. Mundo do host + junção de saves (formato do TOTK). | 8–12 + 10–15 | Dois santuários juntos; save do host certo, o normal intacto. |
| **P6** | O que é só do TOTK: Ultrahand / Fusão / dispositivos Zonai (objetos montados), Recordar, Ascensão, veículos. | aberto | — |

Primeiro marco que vale (P0–P3): **~20–29 dias úteis**. Resultado: 2–4 celulares vendo o Link do outro animado, cada
um no próprio mundo.

## Como achar os endereços do P0

- **Eden no PC com o stub de GDB herdado do yuzu** (conferir se o Eden ainda o tem; é o mesmo TOTK 1.4.3 que já uso
  para os quadros de referência): watchpoint na posição do Link → a função que a escreve → o ator do jogador e o
  `PlayerInfo`-equivalente. É o caminho mais rápido; o celular confirma depois.
- **Cadeia da câmera já conhecida** (`runtime/hle/motion.c`: o nó da câmera do jogador,
  `ExecutePlayerCameraPreUpdate` 0x8749b0): o alvo da câmera aponta para o jogador.
- **Strings como âncora**: `ActorBase`, `ActorInstanceHeap`, `ActorHolder`, nomes de jobs; as funções que as usam e quem
  as chama.
- **Busca na memória** no celular: a posição salva no save de teste (seeds `seed-slot01-1102` etc.) contra floats na
  heap, com `LARECOMP_COOP_PROBE`.
- Achados vão para o cabeçalho de `runtime/coop.c` como no BOTW (endereço canônico 0x70..., o que é, como chamar), com a
  primeira palavra conferida antes de usar, para um build diferente parar o co-op e não o jogo.

## Riscos

Os mesmos do BOTW (confiança total dentro da sala, manutenção de protocolo, exposição legal: só LAN/hotspot e convite,
nada derivado dos arquivos do jogo distribuído, nenhum servidor nosso) e mais:
- engenharia reversa do zero: cada fase depende de achar endereços, e só o jogo rodando mostra o offset errado;
- memória e GPU do TOTK já no limite;
- dois aparelhos de teste compartilhados (filas do POCO e do Note 12).

## Fontes

- [Tears of the Kingdom Online is here with unofficial multiplayer co-op](https://www.generationamiga.com/2026/08/19/tears-of-the-kingdom-online-is-here-with-unofficial-multiplayer-co-op/)
- [Mod traz co-op para Zelda: Tears of the Kingdom](https://criticalhits.com.br/games/mod-traz-co-op-para-zelda-tears-of-the-kingdom/)
- [Zelda Tears of the Kingdom zu zweit? (PC Games)](https://www.pcgames.de/The-Legend-of-Zelda-Tears-of-the-Kingdom-Spiel-67721/News/Online-Mod-1551662/)

## P0: posição do Link (12/12, 20:46-21:00, POCO, cópia do save seed-slot01-1102)

- Busca (LARECOMP_COOP_SCAN, runtime/coop.c): com o Link parado no ponto do save (448.38, 1640.73, 1313.06), ~550 cópias do ponto (tolerância 0,5); andando, ~300 acompanham o Link. Os endereços do heap se repetem entre execuções da mesma cópia (por ex. 0x34492fcc0 nas três).
- Caminho estático de leitura que segue o Link: `[main+0x3a4e6e0]` (bss) → objeto do sistema "ケミカル" (química; vtable main+0x362a7e0, nome em main+0x2cc0af7) → Vec3 em +0x50. Confirmado andando e caindo da ilha (Y 1640 → 1522).
  - É a cópia da posição que esse sistema guarda, não o ator: serve para ler (P1: mandar a posição do host), não para mover o Link.
  - Outras cópias estão em sistemas com nome em japonês: ゲームエフェクト (efeitos), GameUI, Rumble.
- Ainda falta: o ator do jogador (para escrever posição e para o fantoche), a área atual e a criação/remoção de atores. Próximo passo: o inspetor (LARECOMP_COOP_PEEK=<arquivo>, comandos `d`/`p`) nos objetos 0x344923a00 (vtable main+0x362ee78) e nas cópias de região 0x3596xxxxx/0x3668fxxxx, e um teste de escrita para ver qual cópia move o Link.

## P0: atrás do ator do Link (12-13/12)

- Empurrões (LARECOMP_COOP_NUDGE): somar 2 m no x de cada cópia, uma por vez, não moveu o Link. Foram 569 cópias exatas e depois 675 de 0,3 a 3 m acima dos pés (o centro de massa). Nenhuma cópia em coordenadas de mundo é a fonte; cerca de 150 são retratos que ninguém reescreve.
- Vigia (LARECOMP_COOP_WATCH, usando a vigia de faixa do runtime, agora com os registradores do código nativo): a escrita em [main+0x3a4e6e0]+0x50 vem de main+0x7224b8. Essa função (início em main+0x7216f0) passa a posição do jogador a vários sistemas a partir de sp+0x58, que ela copia de [x19+0x2b4] (x, y) e [x19+0x2bc] (z).
- O caminho até x19: this → [+0x10] → [+0x58] (lista de sistemas) → entrada 13 (+0x68) → cast virtual. A entrada 13 é o sistema de câmera ("PlayerCamera", "EventCamera"; vtable main+0x36d8598). Então a posição vem do alvo da câmera do jogador. É mais uma cópia, ainda não o ator.
- A vigia derrubou o jogo duas vezes logo depois de registrar a escrita (SIGSEGV lendo 0x43daebe0818c7 em main+0x1337f8). Antes de usá-la de novo é preciso achar a causa.
- Próximo passo: achar quem grava o alvo da câmera (+0x2b4 no objeto da câmera); o ator do jogador deve estar um passo antes.
- Ferramentas no PC: tools/coop_re_xref.py (quem forma um endereço de main), tools/coop_re_vt.py (funções de uma vtable), tools/coop_re_near.py (acessos perto das referências).

## P0: o alvo da câmera é um ator (13/12, no PC)

- Em main+0x7216f0, o x19 das leituras em +0x2b4 não é o sistema de câmera: é o que main+0x2804d0 devolve. Essa função resolve um link de ator (o padrão do ActorLink): [+8] o slot do ator, [+0x10] o id. O id do slot ([+0x48]) tem de bater; o ator é [slot+0x40] e o estado dele é [ator+0x24] (2..6 vivo, 7..11 indo embora). O link vem da última entrada (0x70 bytes cada) do vetor do sistema de câmera ([+0x28], contagem em [+0x20]).
- Então a posição que a câmera segue é ator+0x2b4 (x, y, z), no ator que a câmera do jogador acompanha: o Link, fora de cenas. Outros campos lidos ali: +0x2c0, +0x2c8, +0x2d4, +0x2dc, +0x2e0, +0x320, +0x32c, e ponteiros em +0x228 e +0x518.
- Busca estática de quem grava +0x2b4: centenas de stores com esse deslocamento no código, sem tipo não dá para filtrar. Fica para a vigia no ator, no celular.
- A queda da vigia: esta branch ainda lê os arquivos com pread direto na memória do jogo (o ae9ac2fb, leitura por buffer, só está na 0.5.5). Um pread numa página que a vigia fechou falha com EFAULT em vez de gerar falta, o jogo segue com um arquivo pela metade, e cai 0,2 s depois no mesmo ponteiro ruim. Além disso, os registradores da vigia ficavam num global que a falta de outra thread sobrescrevia: no primeiro registro deles o x8 não batia com o endereço vigiado.
- Correção (13ad7b6a): plat_write_prepare abre as páginas vigiadas antes de o SO escrever (500 ms); o tratador de sinal só registra o acesso, com os registradores daquela falta, e a thread da vigia escreve no log; a página reaberta conta como escrita para o write tracking; rt_range_watch_once para na primeira escrita do jogo.
- LARECOMP_COOP_ACTOR=1 segue esse caminho no celular: acha o objeto pela vtable main+0x36d8228, segue até o ator, despeja o ator e procura cadeias estáticas até ele. LARECOMP_COOP_WATCH=2 vigia ator+0x2b4 depois disso.

## P0: o ator do Link no celular (13/12, 07:45-08:01, POCO, cópias do save seed-slot01-1102)

- LARECOMP_COOP_ACTOR=1 achou o ator nas 5 execuções, ~60 s depois do primeiro quadro: o objeto da vtable main+0x36d8228 (só um no heap, 0x382c15ed8, ~0,8 s de busca), a lista de 55 sistemas, o sistema de câmera 0x383339910 (vtable main+0x36d8598: o cast devolve o mesmo objeto), 9 entradas de câmera, a última com o link (slot, id) do ator.
- O ator: vtable main+0x3633078, estado 4, nome "Player" em [+0x18], id em +0x10 igual ao do slot. O endereço muda entre execuções (0x369ada438, 0x3698cb768, 0x3698e0c78, 0x369ad9020, 0x3698f1c80); o do objeto da câmera não.
- ator+0x2b4 é a posição do Link: anda junto com ele e é igual à cópia da química (log a cada 2 s andando: x 448,4 → 443,6, z 1313 → 1338).
- Empurrão em ator+0x2b4 (x += 2 m, Link parado): voltou em menos de 2 s e o Link não se moveu. Então +0x2b4 também é cópia, reescrita a cada quadro de uma fonte mais funda (provavelmente o corpo físico). Para mexer num boneco vai ser preciso essa fonte, ou a função de teleporte do jogo.
- Cadeias estáticas até o ator (duas etapas, main+S → Q, [Q+k] → ator): main+0x3ad7528 [+0x330], main+0x3ada570 [+0xa0], main+0x3ada578 [+0xd8], main+0x3ada588 [+0x60], main+0x3adb2b0 [+0x288], main+0x3adba50 [+0x118], main+0x3adba58 [+0x138], main+0x3adbb10 [+0x220], main+0x3adbb18 [+0x2f0], main+0x3adbb40 [+0x178], main+0x3adbb48 [+0x1e0]. Falta conferir quais valem em outras execuções e áreas. O caminho pela câmera já vale, menos em cenas (a câmera pode seguir outro ator).
- A vigia consertada rodou 4 vezes sem derrubar o jogo, mas não pega quem escreve ator+0x2b4: o bloco de 16 KB do ator é tocado o tempo todo por outros campos, e cada toque reabre o bloco. Com o bloco fechado de novo a cada 0,5 ms (LARECOMP_WATCH_READ_PERIOD_US=500) ela pegou ~20 leitores (main+0x1db800, 0x4cc17c, 0x322300, 0x3193b4, 0x300a9c, 0x5e4498, 0x262728, 0x305e54, 0x884a64, 0x5e53c4, 0x193a70, 0x4cc08c, 0x24d794, 0x723ba0, 0x2b0118, 0x29069c, 0x1dae6c, 0x205ac80, 0x884ab8, 0x2906b0, 0x330c50) e nenhuma escrita, também com a faixa a partir de +0x2a0. Quem escreve deve tocar outro campo do ator logo antes, com o bloco já aberto.
- Próximo passo: achar no código quem escreve +0x2b4 (as funções da vtable main+0x3633078 que gravam em +0x2b0..+0x2bc) e, a partir dele, a fonte (o corpo físico) e a função de teleporte.
- Logs: output/coop-re/actor-1213074359.log (cadeias e despejo do ator), actor-1213075634.log (posição andando), actor-1213075908.log (empurrão).

## P0: a fonte da posição e o teleporte (13/12, 12:53-12:56, POCO, cópia gentest-coop-1213125312)

- O ator guarda dois blocos de transformação: o do quadro anterior em +0x284 e o atual em +0x2b4. O atual tem a posição (x, y, z) e depois as linhas da rotação 3x3 em +0x2c0, +0x2cc e +0x2d8; a escala (1, 1, 1) vem em +0x2e4.
- A virtual 64 do Player (main+0x6c9ad0) monta uma matriz 3x4 com esse bloco e, com o bit 0 do segundo argumento, entrega ao corpo físico ([ator+0x228] → +0x50 → +0x20 → [+0x10] → [+8]; o set-transform é a virtual +0xc0 do corpo; o caminho alternativo chama main+0x25a450). Sem o bit 0, só marca o ator ([+0x188] |= 3).
- Teste (LARECOMP_COOP_TELEPORT=1): x += 3 m em +0x2b4 e virtual 64 (ator, 1) pelo guest_call do gancho, na thread do jogo, com os registradores salvos em volta. O Link ficou em x 451,376 por mais de 70 s; a cópia da química acompanhou, e o y assentou 1 cm (1640,729 → 1640,718), como a física faria. O empurrão sem a chamada voltava em 2 s.
- Então a fonte da posição é o corpo físico, e a virtual 64 é o caminho para mudá-la: serve para teleportar o Link e para mover os bonecos no P2.
- A vigia só de escrita (LARECOMP_WATCH_WRITES_ONLY=1) não pegou nenhuma escrita do jogo com o Link parado, por 30 s: a física não reescreve um corpo em repouso. Quem copia do corpo para o ator a cada quadro em movimento ainda não foi achado; para o co-op não é preciso, a leitura em +0x2b4 basta.
- Log: output/coop-re/actor-1213125312.log.
- Falta no P0: a área atual (o nome do mapa e a troca de área), e a criação e remoção de atores (para o boneco).

## P0: criar atores e a área (13/12, 21:07-21:23, POCO, cópias gentest-coop-12132106/1116/1120)

- A criação de atores do jogo é main+0x599670 (108 chamadores; um é a ação de IA ExecuteGenericRequestCreateActor, vtable main+0x3770d00). Argumentos, como essa ação os passa:
  - x0: o gerenciador de atores [main+0x3ad7450];
  - x1: aponta para {const char *nome};
  - x2: a criação, com a posição em +0, a rotação 3x3 em +0xc e a escala em +0x30; em +0x40 um ponteiro, que o outro chamador preenche com main+0x2d027d8; zeros depois, e um byte 3 em +0x90;
  - x3: o handle (8 bytes, que precisa durar);
  - w4: 1; x5 a x7: 0;
  - na pilha: um byte e duas palavras de 0.
- Teste (LARECOMP_COOP_SPAWN=Item_Fruit_A, no quadro 2800):
  - a chamada retorna 1;
  - o handle fica {2, 0} e, um segundo depois, {3, ator};
  - o ator tem o nome "Item_Fruit_A", a mesma vtable do Player (main+0x3633078), estado 3 e a posição pedida em +0x2b4.
- Mas a maçã não aparece e não cai: o y fica 0,5 m acima do chão por 20 s.
  - A ação de IA, nos quadros seguintes, consulta o handle (main+0xc72a00, main+0x2ae4ca0) e chama main+0x1877160(handle, ação+0x28, 1, 0) quando ele fica pronto; senão, main+0xc72a20 e main+0x2ae4d2c.
  - Esse segundo passo deve ser o que põe o ator no mundo: é o próximo a estudar.
  - Na saída, a ação solta o handle com main+0x97df04(handle, 1).
- A área: a busca pelos nomes dos mapas acha 14 mil textos, quase todos tabelas de nomes. Para separar a área atual são precisos saves em áreas diferentes (superfície, Profundezas, santuário); a Ilha do Céu também é MainField. Fica para depois.
- Cuidado: uma execução (21:10) abriu sem as variáveis, por uma corrida com o install. Carregou a pasta save/ do app (uma cópia de teste de 04/12) e não gravou os slots. O script do teste agora fecha o app antes de abrir e para se a cópia do save não estiver em uso.
- Logs: output/coop-re/actor-1213210625.log (área + maçã), actor-1213211648.log (o ator criado), actor-1213212040.log (a posição do ator criado), shot-*.png.

## P0: a maçã no mundo (13/12, 21:54-21:58, POCO, cópia gentest-coop-1213215407)

- O segundo passo é main+0x89fe48(&handle, 1). O handle é um ponteiro para um objeto com o estado em +0 (u16) e o ator em +8:
  - estado 2: carregando; 3: criado; 4: falhou (main+0xc72a20); 5 ou 6: main+0x2ae4cd4.
- Com o estado 3, main+0x89fe48 chama main+0x50d6bc(objeto, 1). Esse, com o bit 0, chama main+0x9d5414(ator, 1, 0), que mexe no estado do ator e nas filas do gerenciador. Depois solta o objeto do handle, zera o handle e devolve o ator.
- A ação de IA faz o mesmo por main+0x1877160(&handle, ação+0x28, 1, 0), que guarda o ator num vínculo em ação+0x28 (main+0x61aa24).
- Teste: maçã criada 2 m ao lado do Link e 1,5 m acima do chão.
  - Um segundo depois, o handle ficou no estado 3, e main+0x89fe48 devolveu o ator.
  - O estado do ator passou de 3 para 4.
  - A maçã caiu de y 1642,23 para 1640,97 (o chão; o Link está em 1640,73) e aparece na tela (shot-1213215407-3.png).
- Então criar um ator no mundo é: main+0x599670 (pedido), esperar o handle chegar a 3, e chamar main+0x89fe48(&handle, 1).
- Depois disso nada guarda o ator: para o boneco é preciso um vínculo (como o da ação, main+0x61aa24), ou seguir o ponteiro conferindo nome e estado.
- Falta no P0: remover o ator, escolher o ator do boneco (um que pareça o Link), e a área atual.

## P0: remover o ator (13/12 no PC; 14/12 03:21-03:30 no Note 12, cópia gentest-coop-1214032115)

- A ação de IA OneShotGenericDeleteThisActor (vtable main+0x37ef048, função de um disparo no slot 34, main+0x2534c54):
  - pega o próprio ator: main+0x9a89c4(nó) = [[nó+8]+8]+0x1f8;
  - chama main+0x63b6b0(ator, 0) ou main+0x63baa8(ator, 0), conforme um bool de entrada.
- main+0x63baa8 é o pedido de remoção:
  - recusa atores nos estados 7 a 11 (já saindo) ou com o bit 0x11 em +0x28;
  - depois mexe nas filas do gerenciador de atores, como o passo que pôs a maçã no mundo.
- main+0x63b6b0 confere [ator+0x1a8] e uma máscara; no estado 4 vai por outro caminho, senão chama main+0x63baa8.
- Teste montado (commit f2d70421, LARECOMP_COOP_DELETE=1): 300 quadros depois de pôr a maçã no mundo, main+0x63baa8(maçã, 0); registra o estado do ator a cada 10 quadros por 120 quadros e tira capturas antes e depois.
- 13/12 à noite o POCO ficou fora (o usuário foi dormir) e o Note 12 caiu do adb: o teste fica para o Note (script no scratchpad, note_actor.sh: entrada por LARECOMP_INPUT, cópia do save de 100%).
- Resultado no Note 12 (Mali, driver do sistema, cópia do save de 100%, entrada por LARECOMP_INPUT):
  - maçã criada no quadro 2820 a 2 m do Link; no quadro 2880 o handle estava em 3 e main+0x89fe48 devolveu o ator;
  - a maçã caiu e rolou ladeira abaixo (y 335,8 → 313,6; z -1331 → -1360), fora da tela;
  - quadro 3180: main+0x63baa8(maçã, 0) devolveu 1, com o estado ainda 4;
  - quadros 3240 e 3300: no mesmo endereço já está outro ator, "Animal_Wolf_A", estado 3, com a mesma vtable. A memória da maçã foi solta e reaproveitada pelo gerenciador: a remoção funcionou, sem erro e sem travar.
  - As capturas não mostram nada, porque a maçã já tinha saído da tela.
- Então remover um ator criado é main+0x63baa8(ator, 0). Depois disso o ponteiro não vale mais: o boneco precisa largar o ponteiro na mesma hora, e nunca ler o ator depois de pedir a remoção.
- Log: output/coop-re/note-actor-1214032115.log, note-shot-1214032115-{pre,a,b}.png.
- Falta no P0: escolher o ator do boneco (um que pareça o Link) e a área atual.

## P0: o boneco e a área (14/12 05:19-05:29, Note 12, cópias gentest-coop-1214051819 e -1214052326)

- O boneco: o romfs não tem um ator pronto com o modelo do Link. Os nomes com "Link" são cenário, crina de cavalo e animações de demo, e os Mannequin_* são só peças de armadura. O SavageWind (BOTW) montou um ator próprio, Dm_CoopLinkE.
- Teste: pedir ao jogo um segundo "Player" pela mesma criação da maçã (main+0x599670, depois main+0x89fe48(&handle, 1)).
  - Criado no quadro 2820 e posto no mundo no 2880, com o estado indo de 3 para 4.
  - Caiu 1,7 m até o chão e ficou parado.
  - Aparece na tela como um segundo Link, de pé, com outra roupa (note-shot-1214051819-a.png). O jogo seguiu sem erro, e a câmera e o controle continuaram com o Link do jogador.
  - Então o boneco do P1 pode ser um segundo "Player". Falta ver se ele lê o controle, se a roupa pode ser trocada e se a animação pode ser comandada.
- A área: LARECOMP_COOP_GDSTR=1 lista os textos do GameData (main+0x5ff61c, duas tabelas; ver o comentário em coop.c).
  - O texto de hash 0x1d6189da é o mapa atual: "MainField" no save de 100% e "OpeningField" no seed-depths-1113, que na verdade está na caverna do começo, sob o castelo.
  - Esse é o texto que main+0x72ca94 compara com "MainField".
  - O texto de hash 0xf74e0e8e parece ser a sub-área ou a última masmorra: "Dungeon080" e "HyruleCastleUnderground".
  - Céu, superfície e Profundezas devem ficar todos em MainField: dentro dele, a altura separa um do outro.
  - Falta conferir com um save dentro de um santuário.
- Logs: output/coop-re/note-actor-1214051819.log (boneco + textos da superfície), note-actor-1214052326.log (textos do OpeningField).

## P1: estado na rede, bonecos e o menu (14/12, branch coop-p1)

- O nosso Link sem busca na memória: `[[main+0x3ad7528] + 0x330]` aponta para o ator "Player". As cadeias para o ator
  foram as mesmas 11 em todos os logs do P0 (POCO e Note 12, cinco runs); o código confere vtable, nome e estado e tenta
  `[[main+0x3ada570] + 0xa0]` e `[[main+0x3adb2b0] + 0x288]` se a primeira falhar.
- O estado enviado 20 vezes por segundo (o `CoopState` do BOTW, sem mudar o protocolo): posição (+0x2b4), direção
  (yaw = atan2(R02, R22) das linhas da rotação), velocidade no chão, `COOP_FLAG_IN_WORLD` e a área = crc32 do mapa (o
  texto do GameData de hash 0x1d6189da, lido direto da tabela, sem chamar o jogo). O app em segundo plano já zera a área
  no `coop_net.c` (herdado do BOTW).
- O boneco de cada jogador no mesmo mapa e a menos de 250 m: um segundo "Player" (criação + `main+0x89fe48`), levado
  todo quadro até a posição recebida (suavizada pela metade a cada quadro, salto acima de 8 m) pela virtual 64. Sai
  quando o jogador some (3 s sem pacote), troca de mapa, passa de 320 m ou a rede para (`main+0x63baa8`, ponteiro largado
  na hora). Numa carga (o nosso Link some) os ponteiros são esquecidos sem remover: o jogo já tirou os atores.
- Teste num celular só: `LARECOMP_COOP_GHOST=<quadros>` cria um jogador de mentira que repete o nosso estado com atraso,
  2 m à direita.
- Menu Multiplayer (`runtime/ui/coop_menu.mm`, aba 11): o do BOTW sem voz, sem modo PC e sem o mundo do host. Apelido,
  salas na Wi-Fi, entrar por endereço / link `totkcoop://` / convite `TOTK-...`, criar sala (porta 47100, senha vazia =
  senha aleatória), convite pela internet, jogadores com ping, remover jogador (host), sair. Não reinicia o jogo: o
  co-op roda enquanto a sala está aberta, e sair remove os bonecos.

### Testes do P1 (14/12, POCO F5 + Note 12 na mesma Wi-Fi, cópias do seed-100pct-1102)

- Fantasma no Note (`LARECOMP_COOP_GHOST=45`): o boneco aparece 2 m à direita do nosso Link e anda atrás dele. Dois
  problemas achados e corrigidos: a tela de título ("TitleScene") tem um "Player" próprio (o boneco nascia na tela de
  título) e, logo depois da carga, o nosso Link fica uns 10 s na origem (o boneco nascia em 0,0,0, saía por "longe" e
  voltava). Agora a TitleScene não conta como mundo e uma posição a menos de 0,5 m da origem em x e z não é enviada.
- A dois (POCO host com `TOTK_COOP_OPEN=1`, Note entra por `TOTK_COOP_PEER`): o Note virou o jogador 1 no primeiro
  segundo, ~20 pacotes por segundo em cada sentido, sem perda que apareça no log. Cada celular criou o boneco do outro 7 a
  9 quadros depois do pedido; nas fotos dos dois, os dois Links aparecem um em cima do outro (mesmo save, mesmo lugar).
- O Note andou ~25 m (para a esquerda e ladeira abaixo) e o POCO recebeu cada passo: a posição real do boneco no POCO
  (lida do ator, +0x2b4, depois da física do jogo) ficou a até 0,2 m da recebida. Três testes a dois e dois fantasmas sem
  crash. POCO a 30 fps, Note ~10 fps (o de sempre).
- Ainda falta, para o P2: o boneco desliza (sem animação de andar/correr), não vira para a direção recebida de forma
  conferida nas fotos, e tem a mesma roupa do nosso Link. O menu foi compilado mas não foi aberto no celular nesses
  testes (a rede subiu pelas variáveis de ambiente).
