# Análise de issues e PRs — 29/11/2026

Escopo: o que mudou em `mamcjr/TOTKDroid` desde a 0.5.0-beta (publicada em 27/11, 18:13 UTC) e as respostas já postadas
em 27/11 (`docs/ISSUE-REPLIES-0.5.0.md` e `docs/ISSUE-REPLIES-OLD-0.5.0.md`). Os logs anexados foram baixados e lidos
(só como texto). O `main` local está em `dc4564f2`, e o código lido é o do `HEAD`. Nada foi postado, fechado, rotulado
ou commitado.

## Resumo: o que é urgente

1. **Crash dentro do driver da Mali ao abrir um passe de render, em dois aparelhos.** O #90 (Mali-G720 r49p1, aos 53
   min, num santuário depois da Ultrahand) e o #88 (Mali-G1-Ultra r54p1, aos 36 min) caem no mesmo ponto: `render_main
   → exec_list → draw → begin_pass` (`exec.c:3254`, o `vkCmdBeginRendering`), dentro do `libGLES_mali.so`. No #90 é uma
   leitura nula (`0x18`). No #88 é um `abort` dentro do `malloc` do driver, sinal de heap corrompido. A pilha foi
   simbolizada com o `libmain.so` RelWithDebInfo de 27/11 15:11, cujos símbolos batem com os do log. Como suspeitos:
   o depth não guardado (`LARECOMP_DEPTH_NONE`, 926862c6) e os alvos deixados fora do passe (`LARECOMP_DETACH`,
   a3a9130b), as duas mudanças só da Mali que mexem nesse `VkRenderingInfo`. **Prioridade alta.**
2. **PR #100 (never-stock): o host import na Mali com manutenção de cache.** No Pixel 9 Pro (G715 r54p3) a Ilha do Céu
   foi de ~1,5 para 29-30 fps. O #88 confirma o potencial: só com `LARECOMP_VK_HOST_IMPORT=1`, já na 0.5.0, a G1-Ultra
   foi de 9-10 para 23-28 fps, mas caiu aos 36 min. A revisão está mais abaixo.
3. **#98 e #93 (EggNoRanTea, G720): as leituras no lugar estão desligadas nas configurações.** Os três logs dele trazem
   `targets a draw writes, sampled by it: copies (settings)`. É por isso que o santuário cai a 4-5 fps, com `fbcopy`
   em 10-21 mil a cada 2 s, o mesmo caso do #65 e do #73. A resposta é rápida: pôr a opção em Automático.
4. **A Ultrahand não pega objetos na Mali (#101, #99 e #97).** O #99 é duplicata do #101 (mesma pessoa, em chinês). O
   #97 é parecido: a mira erra os objetos pequenos ou pega o último. Isso quebra o jogo. Os três vêm de Malis no modo
   de cópias, e não há relato no Adreno. A hipótese, não verificada: algum dado que a GPU escreve e a CPU lê chega
   atrasado nesse modo. O próximo passo é reproduzir no Adreno com *Memória do jogo na GPU* desligada (fica a critério
   do usuário, pela fila do POCO).
5. **O que dá para fechar ou encerrar:** o #91 (revertido em `aa32d02e`, já na 0.5.0), as partes de céu e texto do #95
   (confirmadas corrigidas na 0.5.0) e o #103 (pede links do jogo, como o #74). O #102 só pede para olhar o e-mail.

Abaixo, issue por issue e depois os PRs. Os rascunhos de resposta ficam no fim.

---

## Issues novas ou com atividade depois das respostas de 27/11

| # | Quem / aparelho | GPU / driver / versão | O que relata | Duplicata / relação | Já corrigido? | Prioridade | Próximo passo |
|---|---|---|---|---|---|---|---|
| **#90** | EggNoRanTea, POCO X7 Pro (Dimensity 8400) | Mali-G720 MC7 r49p1, 0.5.0 | Crash aos 54 min, num santuário, depois da Ultrahand | Mesmo ponto de crash do #88; mesma pessoa do #93, #97 e #98 | Não | **Alta** | Responder com A/B de `LARECOMP_DEPTH_NONE=0 LARECOMP_DETACH=0` numa sessão longa; investigar `begin_pass` |
| **#88** | 34361889-afk, Xiaomi 2604FRK1EC (Dimensity 9500) | Mali-G1-Ultra MC12 r54p1, 0.5.0 | `HOST_IMPORT=1`: 15-22 fps (log: 23-28) e trava no santuário. `MEMFD=1 AHB=3`: 8-9 fps. `AHB=3` sozinho: 0,5-2 fps | Crash igual ao do #90; o caso de uso do PR #100 | Não | **Alta** | Perguntar se a imagem estava certa com o host import; build de teste com o PR #100 |
| **#98** | EggNoRanTea, POCO X7 Pro | G720 r49p1, 0.5.0 | 4-5 fps dentro do santuário de gelo e fogo; sombras em blocos | Mesmo caso do #65 e do #73 | Sim: as leituras no lugar estão **desligadas por ele** nas configurações | Média (resposta rápida) | Pedir *Leituras do alvo no lugar* em Automático |
| **#93** | EggNoRanTea | G720 r49p1, 0.5.0 | O chão do Subterrâneo continua preto às vezes; quadrados pretos no mundo aberto; "bem mais fluido" | Família dos quadrados pretos da Mali (#45, #27) | Não | Média | Leituras no lugar em Automático; depois A/B de `LARECOMP_DEPTH_NONE=0` e de `LARECOMP_RT_NARROW=0` |
| **#101** | yan12546, iQOO Z10 Turbo+ (Dimensity 9400+) | Mali-G925 r49p1, 0.5.0, driver do sistema | Ultrahand: o objeto brilha laranja, mas o A não pega (controle físico) | #99 é duplicata; #97 é parecido | Não | **Alta** (quebra o jogo) | Pedir log de uma sessão (o anexo só tem o launcher) e se acontece no toque também; reproduzir no modo de cópias |
| **#99** | yan12546 | (mesmo do #101) | Mirando com a Ultrahand, o objeto não fica verde e não dá para controlar | **Duplicata do #101** | — | — | Responder em chinês e fechar como duplicata |
| **#97** | EggNoRanTea | G720, 0.5.0 | Habilidades da mão direita erram os objetos pequenos ou pegam o último usado (vídeos) | Junto com o #101 | Não | Média-alta | Manter aberto junto com o #101 |
| **#94** | 2035203824-max, Xiaomi 2602BRT18C | Mali-G925 r49p1, 0.5.0 | Logs novos, sem texto | — | O errno 13 foi corrigido: agora abre o arquivo rw. Mas falha a coerência ("the GPU doesn't see the CPU's bytes") e volta ao modo de cópias | Baixa | Explicar que esse driver não tem host import nem AHB coerente; sugerir limpar as variáveis; perguntar do crash da Ultrahand |
| **#95** | never-stock, Pixel 9 Pro | Mali-G715 r54p3, 0.5.0 | Céu escuro e texto invisível **corrigidos na 0.5.0**. Host import sozinho não basta: com `dc cvac`/`civac`, 29-30 fps → PR #100 | PR #100 | Em parte | Média (segue no PR) | Agradecer; o resto segue no #100 |
| **#91** | HallanBR, POCO F7 Pro | Adreno 750, Turnip 26.3 | 51e5275 quebrava a imagem | — | **Sim**: revertido em `aa32d02e`, dentro da 0.5.0 | Baixa | Pedir confirmação na 0.5.0 e fechar |
| **#51** | manitrajessy, Galaxy S24+ | Xclipse 940, SPAL 25.3.3, 0.5.0 | Polígonos esticados **corrigidos**. A sombra do próprio Link ainda pisca (mesmo com *Esperar pelos shaders*, 0 skipped). Triângulos pretos pequenos na grama. radv-xclipse 26.3: tela preta. 27.0: fecha ao carregar o save | — | Em parte | Média-baixa | Agradecer; deixar aberto pela sombra do Link; o RADV fica como não suportado por enquanto |
| **#50** | iDrive6, Zenfone 9 (6 GB) | Adreno 730 (o Turnip 27.0.0 R2 reporta "725"), 0.5.0 | "Shaders OFF 10 fps, ON 25-30, mas engasga e cai para 10 fixo". Mandou save | — | Não | Média | Perguntar qual opção é "Shaders" (*Esperar pelos shaders* ou *Sombras*?). No log: 30 → 9 fps aos ~7 min com menos draws (cara de temperatura ou memória: 6 GB, pss 4 GB) e um STALL de 5 s do watchdog no carregamento |
| **#45** | cabello-182, POCO X6 Pro | Mali-G615 MC6 r44p1, 0.5.0 | Bem mais fluido (15-18, picos >20; o log tem 15-28). Persistem quadrados pretos no reflexo do sol e em algumas sombras | Família do #93 e do #27 | Em parte (fps) | Média | Mesmo A/B do #93 |
| **#61** | joseanibalcordova790-del | Xclipse 530 | "Vou baixar e testar nestes dias" | — | — | — | Nada a fazer agora |
| **#69** | EggNoRanTea | — | Fechado; "raramente crasha agora"; os ícones que faltam são das armas fundidas (#67) | #67 | — | — | Nada |
| **#103** | pouria-jpg | — | Quer link para baixar o jogo e o update em pastas | Igual ao #74 | — | Baixa | Resposta padrão e fechar |
| **#102** | lyy742 ("大佬看一下邮箱", "chefe, olha o e-mail") | — | Pede para olhar o e-mail | Mesma pessoa do #89 (trava depois de um tempo) | — | Baixa | Pedir que poste o log no #89 e fechar o #102 |
| **#96** | leenextX, vivo X300 | G1-Ultra r54p1 | Nada novo depois da nossa resposta | Igual ao #88 | — | — | Esperar; avisar quando sair o build do #100 |
| **#89, #92** | — | — | Nada novo depois da nossa resposta | — | — | — | Esperar |

### Detalhes do que os logs mostram

- **Os dois crashes da Mali (#90 e #88).** Os dois aconteceram no render thread, ao abrir um passe, depois de 36-54 min,
  dentro de santuário, e com o modo de cópias ou o host import. Pilha do #90: `libGLES_mali.so+90e5a8` ← `begin_pass`
  (`exec.c:3254`) ← `draw` (`exec.c:8871`) ← `exec_list` ← `vk_execute_now` ← `render_main` (`async.c:109`). Pilha do
  #88: a mesma, com `malloc → abort` dentro do driver (`libGLES_mali.so+9d041c`). Um driver que aborta no `malloc`
  costuma indicar heap corrompido, e quem corrompeu pode ser o driver ou nós. O passe é aberto com o depth em
  `STORE_OP_NONE` (`pass_dnone`, só na Mali, `exec.c:2425`) e com alvos removidos (`LARECOMP_DETACH`, só na Mali).
  Antes de culpar o driver, vale um A/B longo com `LARECOMP_DEPTH_NONE=0 LARECOMP_DETACH=0`. No #88 a contagem de
  passes chega a 20 mil a cada 2 s perto do crash (`passes 20892`, `breaks 14550`). Muitos passes curtos aumentam a
  chance de bater num bug do driver. Isso é hipótese.
- **#88, o host import já na 0.5.0:** `guest heap imported for shader global memory: 2144 MB`, 23-28 fps (antes 9-10),
  mas o `upload` continua em 2,1-3 GB a cada 2 s. Isso bate com a descrição do never-stock no #95: sem `dc cvac`/`civac`,
  o import não coerente funciona "por sorte" e as cópias continuam. A pessoa escreveu que esse log era do `MEMFD=1`, mas
  o log mostra `LARECOMP_VK_HOST_IMPORT=1`. No fim do log aparecem ~93 mil draws "skipped" a cada 2 s com `compile 0`.
  O mais provável é *Vídeo > Sombras* desligado (`[shadow] skipped`, `exec.c:8983`), e não é bug.
- **#94 (G925 r49p1) e #93/#98/#90 (G720 r49p1):** a 0.5.0 abre o arquivo rw certo (`using #1`), mas o teste de
  coerência falha. As duas GPUs reportam `host import no`, então nem o modo em blocos nem o PR #100 ajudam nesse driver.
  Elas ficam no modo de cópias, com 18-22 fps (G925) e 14-19 fps na ilha (G720).
- **#98, a queda no santuário:** `fbcopy 10548-21830 (read 117-300)` com `copies (settings)`. É a opção desligada pela
  pessoa (talvez para tentar curar o chão preto). Em Automático, a Mali usa as leituras no lugar (`exec.c:5272`).
- **#51 (Xclipse 940):** 30-40 fps estáveis e `wait 7ms`, no modo de cópias com 1,2-1,7 GB a cada 2 s. O que sobra é visual.
- **#50:** `RAM saving on (5249 MB)`, o vertex alias fica desligado abaixo de 10 GB, e o cache de pipelines foi
  descartado como incompatível na primeira execução (`ignoring unreadable ... pipeline cache`). Isso é normal depois de
  trocar de versão.

## Issues antigas (a última palavra é nossa)

26 issues abertas estão esperando quem reportou há 5 a 15 dias: #78, #76, #71, #68, #60, #59, #56, #55, #46, #43, #41,
#40, #38, #37, #30, #29, #21, #20, #19, #16, #15, #13, #9, #8, #7 e #4. Nada novo. Sugestão: numa varredura daqui a ~1
semana, fechar as que não tiverem resposta, com "reopen if it still happens on 0.5.0-beta". Antes disso, só o #76 e o
#67 (fundo preto nos menus e ícones de armas fundidas) seguem como bugs confirmados e abertos.

---

## Pull requests

Os diffs foram lidos com `gh pr diff`, sem checkout. Para ver se aplicam, usei `git apply --check --cached` com um índice
temporário (`GIT_INDEX_FILE`). O índice e a working tree reais não foram tocados. Os diffs estão salvos no scratchpad da
sessão (`prs/pr100.diff` e `prs/pr80.diff`).

### PR #100 (never-stock): host import na Mali, render passes clássicos, pre-rotation, resolução dinâmica e engasgos nas cidades (+754 −135)

**Aplica limpo** sobre `dc4564f2`. Não tem comentários nem reviews.

**O que muda:**

- **device.c**
  - Host import automático na Mali com 7 GB ou mais e *Memória do jogo na GPU* ligada, exceto na G2-Ultra.
  - BDA ligado também com o import.
  - Render passes clássicos por padrão na Mali (`LARECOMP_NO_DYNAMIC_RENDERING`).
  - Pre-rotation do swapchain na Mali (`LARECOMP_PREROTATE`).
  - Na primeira execução numa Mali, a resolução fica Dinâmica, e o tempo de GPU passa a alimentar o `output_scale`.
- **exec.c**
  - Coerência manual do heap importado, que não é coerente (memory type `0xb`): um bitmap das leituras, com `dc cvac`
    antes do submit, e as faixas escritas pela GPU, com `dc civac` quando ela termina.
  - `gmem_import` reescrito (usage UBO+BDA e escolha do memory type).
  - Write tracking no heap inteiro.
  - Ler o depth passa a quebrar o passe em vez de copiar D32S8.
  - Na Mali: `pipe_keep` 3800, `pipewait` de 4 ms por quadro e o limite dos workers em 300 MB.
  - `depth_none_on` deixa de exigir dynamic rendering.
- **translate.c**: o compute com `maxwell_gmem_bda` deixa de usar o mapa `gfast_`.
- **async.c**: um pool de 8 buffers para as cópias de command list, ligado por padrão.
- **shaders.c**: SGSR1 com `texture()`/`textureGather` fora do Turnip; a rotação no `present.vert`.
- **textures.c**
  - A escala real da alocação (`asx`/`asy`).
  - O span de upload de RT linear limitado a `pitch*height`.
- **output_scale.c**: uma guarda de "CPU-bound": com a GPU abaixo de 75% do orçamento, a escala não baixa.
- **android.c**: `plat_render_follow_clock` ignora os núcleos pequenos (`cpu_capacity < 512`).

**Riscos:**

1. **Regressão na Mali sem import (verificada).** Hoje o `main` define `LARECOMP_VK_NO_GRES=1` para toda Mali que
   *oferece* host import (`device.c:568-572`, o texto sumindo na G1-Ultra r54p1 do BOTW #121). O PR muda essa decisão de
   lugar. Com isso, uma Mali r54 com menos de 7 GB, ou com a memória do jogo na GPU desligada, volta a usar a arena. O
   comentário do #121 também foi apagado.
2. **Efeitos no Adreno.** No 7xx/8xx em Automático o `gmem_bda` já fica ativo, porque o heap passa do
   `maxStorageBufferRange`. Fora da Mali e sem gate ficam:
   - a mudança do compute em translate.c;
   - o `gfast_prepare` (sem `!host_import`);
   - uma barreira nova depois de dispatch que grava na memória global;
   - a quebra de passe por leitura de depth (roda sempre que as leituras no lugar estão ligadas, ou seja, no Turnip em
     Automático);
   - os timestamps da resolução dinâmica;
   - o SGSR por gather no driver da Qualcomm e no Xclipse;
   - o `asx`/`asy`.

   É o mesmo tipo de risco do 51e5275 (#91).
3. **A coerência é heurística.** As leituras cobertas são os storage buffers ±64 KB e os primeiros 64 bytes de cada UBO,
   tratados como ponteiros com janela de 256 KB. Um acesso por BDA fora disso lê dados velhos. Foi testado num só
   aparelho (Pixel 9 Pro r54p3). O #88 mostra que a G1-Ultra r54p1 roda o import sem isso, mas cai aos 36 min. Ainda
   não se sabe se é a mesma causa.
4. **Memória e threads.**
   - O pin de 2144 MB vale também em aparelhos de 8 GB.
   - O pool de cópias guarda até 8 buffers e nunca encolhe.
   - `gmem_rblk` e `gmem_rdirty` não são atômicos. Parecem ser de uma thread só, mas a thread de replay não foi
     verificada.
   - A pre-rotation não recria o swapchain ao girar 180°, porque o Android ignora `SUBOPTIMAL`. Perde o ganho, mas a
     imagem provavelmente não quebra (suposição).

**Recomendação: aceitar com mudanças.** É o maior ganho em aberto para a Mali r54 (G715, G1-Ultra: #95, #88, #96), mas
não ajuda as Malis r49p1 (G720, G925), que não oferecem host import. Pedir:

- o `NO_GRES` de volta para toda Mali que oferece a extensão;
- tudo o que alcança o Adreno atrás de `host_import`/Mali, ou um A/B no Adreno 750/830;
- confirmação de que desligar a memória do jogo na GPU volta às cópias.

Pre-rotation, render passes clássicos, `pipe_keep`/`pipewait` e o follow-clock podem entrar como estão. Depois do merge,
um build de teste para o #88, o #96 e o #95.

### PR #80 (RuriMeiko): otimizações para Mali, vertex input dinâmico, descriptor templates e near plane (+1234 −141)

**Não aplica.** Conflita em `device.c` e `exec.c` (base `3cd3ade`, 41 commits atrás). Também **não compila**: os campos
novos de `ShaderKey`/`ShaderInfo` quebram os `_Static_assert` de `shader_meta_cache.h`. Você já comentou em 27/11
pedindo rebase e divisão, e o PR não mudou desde então.

**Já está no `main`, em outra forma:**

- o vertex input dinâmico (`e27ba76e`);
- a prioridade e o condvar dos builds (`8097da0f`);
- o depth em `STORE_OP_NONE` (`926862c6`).

O #100 cobre os render passes clássicos na Mali e o follow-clock.

**Riscos:** ficam ligados em todas as GPUs:

- o near plane empurrado para 0,90 m (1,50 m no zoom), com recorte perto da câmera: paredes, cavernas, a mira e a
  Ultrahand;
- os descriptor update templates, o cache 4-way de sets e o `GCOPY_TAB` 8192, na mesma área que quebrou a imagem no #91;
- o ADPF: o limite térmico de threads, o clamp de 105% e o re-pin.

**Recomendação: pedir mudanças.** Reforçar o pedido de divisão, apontar o que já entrou e dar um prazo (~2 semanas)
antes de fechar.

### Rascunhos de comentário nos PRs (inglês)

**#100:**

> Thanks a lot, this is a huge result (1.5 → 30 fps on the Sky Island) and the write-up is excellent. #88 backs it up:
> a Mali-G1-Ultra r54p1 went from 9-10 to 23-28 fps with `LARECOMP_VK_HOST_IMPORT=1` alone on 0.5.0. I'd like to merge
> it, with a few changes first:
>
> 1. device.c: main sets `LARECOMP_VK_NO_GRES` for every Mali that *offers* the import (BOTW #121: text missing on a
>    G1-Ultra r54p1). Since the import decision now runs first, a Mali under 7 GB, or with *Game memory on the GPU* off,
>    gets the arena back. Please keep NO_GRES keyed on the extension being offered, and keep the #121 note.
> 2. Some changes reach Turnip on Adreno 7xx/8xx, where `gmem_bda` is already on under Automatic: the translate.c compute
>    change, `gfast_prepare` (the dropped `!host_import`), the new barrier after dispatches that store to global memory,
>    and the depth-read pass break (in-place reads are on there). Please gate them on host_import/Mali, or post an A/B
>    on an Adreno 750/830.
> 3. The Dynamic resolution timestamps and the CPU-bound guard, SGSR through textureGather off Turnip (Qualcomm's driver,
>    Xclipse) and asx/asy affect every GPU: same request.
> 4. The read coverage for the non-coherent heap is heuristic (storage buffers ±64 KB, the first 64 bytes of UBOs as
>    pointers). Could you confirm that turning *Game memory on the GPU* off falls back to copies, and say whether you
>    saw any missing text or garbage in menus or shrines?
>
> Pre-rotation, classic render passes with depth-none kept, pipe_keep/pipewait and the follow-clock fix look good as
> they are.

**#80:**

> A quick follow-up to my last comment: this still conflicts with main (device.c, exec.c), and it doesn't build against
> shader_meta_cache.h's size asserts. Dynamic vertex input, build priorities and depth STORE_OP_NONE are already in main
> in another form, and #100 brings classic render passes on Mali and the follow-clock change. The pieces I'd take, as
> separate PRs rebased on main: the Mali ADPF GPU duration; the UNIFORM_BUFFER_DYNAMIC fix; the cbuf_info stack staging;
> colour STORE_OP_NONE as opt-in. Everything that changes all GPUs (the near plane, descriptor templates, the 4-way set
> cache, GCOPY_TAB, the ADPF thermal cap/clamp/re-pin) needs to be opt-in or come with an Adreno A/B. The near plane
> only as opt-in, after a comparison with Eden. If I don't hear back in about two weeks I'll close this one, and the
> pieces can come as new PRs.

---

## Rascunhos de resposta

Postados em 29/11 (os 15, e os dois comentários nos PRs #100 e #80), com #99, #103 e #102 fechadas. No #98 o caminho virou "Settings > Driver compatibility"; no #50, o overlay "Detailed shows the temperatures".

### #98 - inglês

Thanks for the log! Your shrine drop has a clear cause: in your settings, *Draw-target reads in place* is turned off
(the log says `targets a draw writes, sampled by it: copies (settings)`). Inside shrines the game then copies a draw
target 10,000-20,000 times every 2 seconds, which is the 4-5 fps. Please set it back to **Automatic** (on the start
screen, under Driver compatibility) and check the same shrine again. On Mali, Automatic reads those targets in place.

If you turned it off because of the black ground in the Depths, please say so: that helps with #93.

### #93 - inglês

Thanks for testing 0.5.0. Two things from your log:

- *Draw-target reads in place* is off in your settings. Please set it to **Automatic** first (see #98), then check
  whether the black ground and the black squares change.
- The block mode can't help on your driver: it now starts correctly, but the GPU doesn't see what the CPU writes into
  those blocks, so it falls back to copies. You can clear `LARECOMP_VK_MEMFD=1 LARECOMP_VK_MEMFD_AHB=3`.

If the ground is still black, two A/B runs would narrow it down, one at a time in Driver variables:

1. `LARECOMP_DEPTH_NONE=0`
2. `LARECOMP_RT_NARROW=0`

Each one turns off a Mali-only change. A screenshot and a log of the same spot with each would help.

### #90 - inglês

Thanks, this log is very useful. The crash isn't in the game's code: it's inside the Mali driver, right as TOTKDroid
starts a render pass. Another player's Mali-G1-Ultra (#88) crashed in exactly the same spot after ~36 minutes, so it's
not your phone.

Two Mali-only changes touch that step. Could you play a long session (40+ minutes, shrines included) with this in
Driver variables?

`LARECOMP_DEPTH_NONE=0 LARECOMP_DETACH=0`

If it still crashes, attach `totkrecomp-log-previous.txt` as before. If it doesn't, that points at one of the two. Please
also set *Draw-target reads in place* back to Automatic (see #98).

### #88 - inglês e chinês

Thanks for testing all three! Your first log was actually with `LARECOMP_VK_HOST_IMPORT=1` (the log shows it). With it,
the game memory was imported (`2144 MB`) and the Sky Island ran at 23-28 fps instead of 9-10. That's the best result
on a Mali-G1-Ultra so far.

Two questions about that run: did the picture look right (no flicker, no wrong textures)? And the freeze in the shrine
was a crash inside the Mali driver as a render pass started, the same as #90.

Another contributor's pull request (#100) adds what this mode was missing on Mali: it keeps the CPU's and the GPU's
caches in step. When there's a test build I'll post it here. Until then, `LARECOMP_VK_HOST_IMPORT=1` is the one to keep.
The block mode (`MEMFD_AHB`) doesn't work on your driver.

感谢三种都测试了！你的第一份日志实际上用的是 `LARECOMP_VK_HOST_IMPORT=1`（日志里写着）。用它时游戏内存被导入了（`2144 MB`），
空岛上 23-28 帧，之前是 9-10 帧，这是目前 Mali-G1-Ultra 上最好的结果。

关于那次运行有两个问题：画面正常吗（没有闪烁、没有错误的贴图）？神庙里的卡死其实是 Mali 驱动在开始一个渲染过程时崩溃，和 #90 一样。

另一位贡献者的 PR（#100）补上了这个模式在 Mali 上缺少的部分：让 CPU 和 GPU 的缓存保持一致。有测试版本时我会发在这里。在那之前，
请保留 `LARECOMP_VK_HOST_IMPORT=1`。分块模式（`MEMFD_AHB`）在你的驱动上不起作用。

### #101 - inglês

Thanks for the detailed report. The attached log ends at the start screen, so it doesn't show the game yet. Could you:

1. Turn on **Save a log file**, load your save, try to grab something with Ultrahand a few times, and attach
   `totkrecomp-log.txt`.
2. Say whether it fails with the touch controls too, or only with the controller.
3. Say whether it fails with every object, or only some.

Two other Mali players reported something close (#97: the aim misses small objects or grabs the last one), and nobody
on Adreno so far. So it may come from how Mali phones copy the game's memory, and your log helps check that.

### #99 - chinês e inglês

感谢反馈！这和 #101（也是你提交的）是同一个问题，我们在 #101 继续跟进，这个先关闭。请在 #101 附上进入游戏后使用究极手的日志。

Thanks! This is the same as #101 (also yours), so I'll close this one and follow up there.

### #97 - inglês

Thanks for the videos. Two players on Mali reported problems with Ultrahand aiming (#101: an object glows but can't be
grabbed). Your videos help a lot. Does it happen more in some places (shrines, the Sky Island), and with the touch
controls too? I'll keep this open next to #101.

### #94 - inglês e chinês

Thanks for the new logs. With 0.5.0 the block mode now opens the right file, but the check right after fails: your
driver's GPU doesn't see what the CPU writes into those blocks, so the game goes back to copies. Your driver also
doesn't offer the other mode (host import), so for now neither experimental mode helps on this Mali-G925. You can clear
the Driver variables. In your log the Sky Island ran at 18-22 fps, and 30 in lighter areas.

Did the crash with Ultrahand happen again?

感谢新日志。0.5.0 的分块模式现在打开了正确的文件，但随后的检查失败：你的驱动里 GPU 看不到 CPU 写进这些内存块的数据，所以游戏又回到了
复制模式。你的驱动也不支持另一种模式（host import），所以目前这两个实验模式对这台 Mali-G925 都没有帮助，可以清空驱动变量。日志里空岛
是 18-22 帧，轻一些的地方 30 帧。

使用究极手时的崩溃又出现过吗？

### #95 - inglês

Great news on the sky and the text, thanks for confirming! And thank you for the deep dive into host import on r54p3 and
for #100. I'm reviewing it there. The speed part continues in the PR.

### #91 - inglês

51e5275 was reverted before 0.5.0-beta (aa32d02e). Could you confirm the Sky Island looks right on 0.5.0? Then I'll close
this. Thanks again for the bisection.

### #51 - inglês

Thanks for testing everything so carefully! Good to hear the stretching is gone.

- **Link's shadow:** noted. Since *Wait for shaders* doesn't change it and nothing is skipped, it isn't a shader being
  built. I'll keep this open for it.
- **The small black triangles:** if you can, a screenshot where one shows up helps.
- **radv-xclipse:** for now TOTKDroid only works with Samsung's own driver on the Xclipse 940. The black screen on 26.3
  and the crash on load on 27.0 are noted, but not on my list yet.

### #50 - inglês

Thanks for the logs and the save! Which option is "Shaders" here: *Video > Wait for shaders*, or *Video > Shadows*?

In the log, the game ran at 25-30 fps and then dropped to ~9 after about 7 minutes, while it drew fewer things than
before. That usually means the phone got hot and slowed down, or ran short of memory (6 GB). Could you try once with
the overlay on (it shows the GPU clock) and see whether it drops at the same time? If you can, please also try the
system driver instead of Turnip 27.0.0.

### #45 - português

Valeu pelo teste longo! Que bom que ficou mais fluido.

Os quadrados pretos no reflexo do sol e em algumas sombras também apareceram numa Mali-G720 (#93). Para achar qual
mudança da Mali está envolvida, você pode testar uma de cada vez em *Variáveis do driver*, no mesmo lugar?

1. `LARECOMP_DEPTH_NONE=0`
2. `LARECOMP_RT_NARROW=0`

Um print e o log de cada um ajudam. Se nenhum mudar nada, é outra coisa, e isso também ajuda.

### #103 - inglês

TOTKDroid doesn't provide game files, and links to them can't be shared here. You need your own copy of *Tears of the
Kingdom* with update 1.4.3, dumped from your Switch, as `exefs` and `romfs` (or the `romfs` as a single `romfs.bin`).
Closing as the same question as #74.

### #102 - chinês e inglês

感谢！这个项目只在 GitHub 上处理问题，不通过邮件。如果是 #89 的卡死问题，请把日志（`totkrecomp-log.txt` 和
`totkrecomp-log-previous.txt`）直接附在 #89 里。这个先关闭。

Thanks! Support for this project happens here on GitHub, not by email. If it's about the freeze in #89, please attach the
logs there. Closing this one.
