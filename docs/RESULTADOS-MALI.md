# Resultados Mali — M01 a M04 (15/12/2026)

Execução da primeira entrega de `docs/TODO-MALI-CLAUDE.md` (arquivo da cópia de trabalho, fora do git): diagnóstico de texturas BC (M01), espera dos BC shadows (M02), detecção do divisor de instâncias (M03) e
uma referência medida no Redmi Note 12 Pro+ (M04). O alvo são as Mali em geral; o Note é o aparelho de medição. Branch `feat/mali-diag`, sobre `origin/main` e4489dee.

## Alcance: Mali em geral

O código não tem nada específico do G68. O trace, a medição dos shadows e a decisão do divisor rodam em qualquer
Mali e qualquer driver (ARM, MaliSX2, PanVK). O G68 é a única Mali do laboratório, então as medições vêm dele. Esta
tabela separa o que deve valer para as outras Mali do que não vale, com a evidência que já temos dos logs dos
jogadores.

| Medido no G68 | Outras Mali | Evidência |
|---|---|---|
| Driver da ARM sem BC (`BC 0`): BC1 vira ASTC 4×4, BC3/BC4/BC5 são expandidos na CPU | Vale para todas no driver do sistema | `BC 0` no r32p1 (Note) e no G720 MC7 r49p1 (17 logs, POCO X7 Pro). O PanVK do G720 também não tem BC |
| BC é 40% das texturas vivas no driver da ARM (412 de 1023 MiB), 50–54% na Ilha do Céu | A proporção depende da cena, não da GPU. Pesa mais nas Mali com 4–6 GB | O G720 r49p1 fica em `gpu mem 2336 MB` no mundo, perto do r32p1 (2144 MB) e acima do MaliSX2 (1632 MB) |
| MaliSX2 amostra BC1/BC3 nativos | Só nas GPUs do MaliSX2 (G57, G68, G77, G610, G615, G710) | Lista da v2.0.0 do MaliSX2 (análise de 13/12, fora do git) |
| BC shadows só na abertura | Vale para todas: é o jogo desenhando em texturas BC, que nenhuma Mali renderiza | Mesmo quadro (~115) nos dois drivers e nas duas cenas, também andando na Ilha do Céu |
| Conversão na CPU ≤ 0,74 ms por quadro, pior nível 9,8 ms | Cresce nas CPUs mais fracas (G52, G57) e cai nas mais fortes (G720, G925, G1-Ultra) | Não medido fora do Note |
| Divisor: MaliSX2 só EXT, r32p1 nenhuma | Depende da versão do driver | Os logs antigos só falavam do divisor quando a feature faltava; a linha nova registra KHR, EXT e limite em qualquer Mali |
| Quadro limitado pela GPU (G-buffer 1600×896, 31%) | Só no G68 MC4 e em Mali pequenas | No G720 r49p1 os logs mostram 10–18 fps com 100–180 MB de upload a cada 2 s; no G1-Ultra r54p1 (0.4.0), 1,1–1,7 GB (modo de cópia) |

## Ambiente

| Item | Valor |
|---|---|
| Revisão base | `origin/main` e4489dee (APK debug, versionCode 17, md5 ca0c9e1a…) |
| Revisão instrumentada | `feat/mali-diag` sobre e4489dee (APK testado md5 fb853215…; o código final só muda nomes de formato ASTC na tabela do trace) |
| Aparelho | Redmi Note 12 Pro+ (22101316UCP, "rubypro"), Dimensity 1080, Mali-G68 MC4, 8 GB |
| Android | 14, HyperOS OS2.0.20.0.UMOCNXM (UP1A.231005.007) |
| Driver MaliSX2 0.7.0 | driverID 9 (ARM proprietário), driverInfo `v1.r44p1-malisx2.0.7.0.s564adafc16b0`, apiVersion 1.3.368, **Vulkan 1.3** efetivo. `textureCompressionBC` 0, mas BC1 e BC3 amostráveis: ficam nativos; BC4/BC5 são expandidos |
| Driver do sistema | driverID 9, driverInfo `v1.r32p1-01eac0.fdc5c778fea891c0453057246e18e215`, apiVersion 1.1.177, **Vulkan 1.1 com extensões de 1.3**. Sem BC: BC1 → ASTC 4×4, os demais expandidos na CPU |
| Render passes | clássicos nos dois drivers (padrão em Mali, `[vk] no dynamic rendering (Mali default)`): a comparação com `LARECOMP_NO_DYNAMIC_RENDERING=1` não se aplica |
| Entrada dinâmica de vértices | desligada nos dois (`driver excluded by default`): no aparelho só o caminho estático rodou; o dinâmico está coberto pelos testes de CPU |
| Save | cópia nova de `seed-100pct-1102` por execução (`LARECOMP_SAVE_SEED` / `LARECOMP_SAVE_DIR`), carregado por toques roteirizados (A nos quadros 600–1500); mundo a partir do quadro ~1300, câmera parada no ponto do save |
| Configurações | arquivo de teste (`LARECOMP_SETTINGS`): resolução 50%, upscaler FSR 1, FXAA, 30 fps, sombras ligadas |
| Duração | 200 s por execução, ~115 s de mundo (~800 quadros) |

**Medição.** FPS do mundo vem do contador das linhas `[vk]` (quadros ≥ 1300). p50, p95 e p99 vêm dos instantes de
apresentação do SurfaceFlinger (`dumpsys SurfaceFlinger --latency` na camada BLAST do jogo, a cada 8 s), contando só
intervalos entre linhas da mesma captura, a partir de 5 s depois do quadro 1300. São tempos de apresentação, não
duração de GPU. O painel roda a 120 Hz, então os intervalos são múltiplos de 8,33 ms. Scripts:
[tools/mali_ref_runs.sh](../tools/mali_ref_runs.sh) e [tools/mali_ref_analyze.py](../tools/mali_ref_analyze.py).

## Tabela

| Build e aparelho | Cena e variante | p50/p95/p99 ms | FPS mundo | CPU/GPU ms | Espera BC ms/quadro | BC vivo/pico MiB | Imagem e estabilidade |
|---|---|---|---|---|---|---|---|
| base e4489dee · Note 12 · MaliSX2 0.7.0 | save 100%, câmera parada; diagnóstico desligado (b1, b2, b3) | 140,5/157,0/172,0 · 140,5/157,0/165,3 · 148,7/157,1/173,5 | 6,99 · 6,98 · 6,92 (média 6,96) | não medido | não medido | não medido | igual à instrumentada; 0 intervalos > 200 ms; sem perda de dispositivo |
| instrumentado · Note 12 · MaliSX2 0.7.0 | idem; diagnóstico desligado (i1, i2, i3), alternado com a base | 148,8/157,0/165,3 · 140,5/157,0/165,3 · 140,5/157,0/157,0 | 6,85 · 6,97 · 7,02 (média 6,95; −0,2%) | não medido | não medido | não medido | igual; 0 intervalos > 200 ms |
| instrumentado · MaliSX2 | `TEXTURE_TRACE=1` + `VK_PROF=1` (p1) | 148,8/165,3/173,6 | 6,77 | thread de render: 105–138 ms em `backend exec`, dos quais 51–78 ms esperando a GPU (~60 ms de CPU) | 0 no mundo (6 resoluções no quadro 115, 215 ms) | BC4→R8 87/111; BC5→RG8 4/4; BC1 nativo 113 (picos 141 + 90); BC3 nativo 14; total vivo 609, pico 774 | igual |
| instrumentado · MaliSX2 | `TEXTURE_TRACE=1` (w0, aquecimento) | sem dados (camada errada no script, corrigido depois) | 7,08 | — | 0 no mundo (6 no quadro 115, 232 ms) | BC4→R8 86/110; BC5→RG8 12/12; BC1 nativo 110; total vivo 605, pico 769 | igual |
| instrumentado · MaliSX2 | `GPUPROF_AT=1800` (g1) | 148,7/157,0/165,3 | 6,90 | GPU 147,5 ms no quadro 1800 (ociosa 0,1 ms) | — | — | igual |
| instrumentado · Note 12 · driver do sistema r32p1 | `TEXTURE_TRACE=1` (s0, primeira execução nesse driver: pipelines compilados durante o carregamento) | 165,3/181,8/198,4 | 5,08 | — | 0 no mundo (6 no quadro ~115, 405 ms) | BC1→ASTC 226/402; BC4→R8 101/129; BC3→RGBA8 64/76; BC5→RG8 20/21; total vivo 1023, pico 1252 | igual; 4 intervalos > 200 ms |
| instrumentado · r32p1 | diagnóstico desligado (s1) | 165,3/190,1/206,6 | 5,99 | — | — | — | igual; 16 intervalos > 200 ms |
| base · r32p1 | diagnóstico desligado (s2, a última, aparelho mais quente) | 165,3/181,8/190,1 | 6,10 | — | — | — | igual; 2 intervalos > 200 ms |

A diferença entre base e instrumentado com o diagnóstico desligado no MaliSX2 (−0,2%) fica dentro da variação do
próprio controle (6,92 a 6,99). No r32p1 há uma execução de cada (−1,8%, com a base rodando por último), então essa
diferença não permite conclusão. A temperatura da bateria subiu de 35,9 °C para 39,0 °C ao longo do primeiro bloco;
a ordem alternada compensa parte disso.

## M01 — custo e residência das texturas BC

`LARECOMP_TEXTURE_TRACE=1` mantém as três linhas por tipo de antes e agora imprime, a cada linha `[vk]`
(`LARECOMP_FPS_INTERVAL`, 2 s), estas tabelas:

- `residency`: memória viva, imagens, tamanho do jogo (guest), pico e aposentado em voo; depois, as 12 maiores
  linhas por par de formato (NVN → Vulkan original → formato da imagem) e tipo (`native`, `bc-native`, `bc1-astc`,
  `bc-expand`, `astc-cpu`, `bc-shadow`), com bytes físicos (tamanho da alocação na VMA), bytes do jogo, a razão
  entre os dois e imagens feitas e liberadas;
- `uploads by CPU time`: níveis, blocos, bytes de entrada, staging e tempo de CPU por nível (do deswizzle até a
  cópia), com total e máximo e o custo por quadro da janela;
- `bc-shadow`: a linha do M02.

A residência é contada pela alocação, não pela textura. Um reenvio aumenta o tráfego, mas não a residência. Uma
imagem guardada pelo cache de conteúdo continua viva. Uma imagem destruída pelo jogo fica como "aposentada" até
`vk_collect_dead` liberá-la de fato. Views nunca são contadas. Com o trace desligado, o custo é um teste de flag por
imagem e por nível, sem varredura, leitura de volta ou alocação.

**Medido no Note (mundo, câmera parada):**

| | MaliSX2 0.7.0 | r32p1 (sistema) |
|---|---|---|
| Texturas vivas / pico | 605–609 MiB / 769–774 MiB (guest 761 MiB) | 1023 MiB / 1252 MiB (guest 778 MiB) |
| Derivadas de BC vivas | 211–218 MiB (BC1/BC3 nativos 114–127, BC4→R8 86–87, BC5→RG8 4–12) | ~412 MiB (40%): BC1→ASTC 226, BC4→R8 101, BC3→RGBA8 64, BC5→RG8 20 |
| Expansão física/guest | BC4→R8 ×1,89 | BC1→ASTC ×1,85; BC4→R8 ×2,24; BC3→RGBA8 ×5,5; BC5→RG8 ×4,8 |
| CPU de upload no mundo | 0,22 ms/quadro (p1); 0,74 ms/quadro (w0, BC4 0,51) | 0,66 ms/quadro (BC1→ASTC 0,45; BC3 0,09; BC4 0,08) |
| Pior nível | 9,8 ms (BC4→R8, w0) | 7,6 ms (BC3→RGBA8) |

No r32p1, formatos nativos também ocupam bem mais que o tamanho do jogo: R8G8 ×3,26 (112 MiB vivos contra 34,5 do
jogo) e R16 ×1,40. No MaliSX2 os mesmos formatos ficam em ×0,97 e ×0,69. Isso não vem de BC: é o tamanho que o
driver pede para a imagem, e vale investigar à parte.

## M02 — espera nos BC shadows

Cada resolução agora é medida: eventos, fatias, níveis, bytes lidos da GPU e reenviados, espera
(`renderer_flush` + `vk_readback_ready`, que inclui o trabalho anterior da fila), decodificação, gravação do reenvio,
quadros afetados, pior quadro e janelas sem nenhuma resolução. A linha antiga (as 8 primeiras, depois 1 a cada 64)
continua.

**Medido:** são 6 resoluções por execução, todas no quadro ~115 da abertura. O BC4 3D de 32³ e 64³ é desenhado como
R32G32_UINT: são os volumes de ruído. A espera soma 215–232 ms no MaliSX2 e 405 ms no r32p1. Uma única espera, de
~220 ms, inclui o trabalho da abertura que ainda estava na fila; as outras ficam em 1–4 ms. A decodificação leva ~4 ms e a gravação 0,7 ms.
No mundo não houve nenhuma: 96 de 97 janelas ficaram sem resolução. É raro e barato fora da abertura, então **o M06
fica adiado**, como previsto no aceite.

## M03 — divisor de instâncias

- A decisão ficou testável em [vk_divisor.h](../runtime/nvn/vulkan/vk_divisor.h): KHR quando listada, senão EXT,
  senão nenhuma. A feature `vertexAttributeInstanceRateDivisor` é consultada numa só estrutura, porque o sType da
  EXT é alias do da KHR. `maxVertexAttribDivisor` vem das propriedades da extensão escolhida (0 informado = mínimo da
  especificação, 65535) e `supportsNonZeroFirstInstance` vem da KHR. A API continua limitada a 1.3.
- O caminho estático (chave de pipeline em exec.c) e `vk_build_dyn_vi` (dyn_vi.h) passam cada stream por
  `vk_divisor_map`. NVN 0 continua por vértice (nunca vira divisor Vulkan 0), 1 não precisa de extensão e acima
  de 1 vale o divisor pedido quando há suporte e ele cabe no limite; fora disso vira 1, uma aproximação.
- Os pedidos acima de 1 são contados antes da redução, e o primeiro (e o primeiro aproximado) vai para o log com o
  contexto: stream, stride, caminho, fs e quadro. Os draws com divisor acima de 1 também são contados, assim como os
  que partem de um firstInstance não zero num driver que não promete suportá-lo. O total sai em
  `[vk] divisors (...)` quando muda. Não há draws indiretos no Vulkan: os do NVN são lidos na CPU.
- O log de capacidade é sempre uma linha `[vk-cap] instance divisor: <extensão> - <motivo> (KHR …, EXT …, feature …,
  max …, non-zero firstInstance …)`.

**Medido:** o MaliSX2 0.7.0 lista só a EXT (revisão 3, feature sim, máximo 4294967295), então o comportamento é o
mesmo de antes. O r32p1 não lista nenhuma das duas. Em nenhuma das 8 execuções instrumentadas o jogo pediu divisor
acima de 1 nesta cena, então **o M08 não tem caso para emular aqui**. A mudança só altera o comportamento em
drivers que listam apenas a KHR; antes, eles ficavam sem divisor.

**Testes:** [tools/test_vk_divisor.c](../tools/test_vk_divisor.c) tem 227 verificações e cobre KHR só, EXT só,
ambas, nenhuma, feature falsa, feature não consultada, limite excedido, `LARECOMP_VK_DIVISOR`, divisores 0, 1, 2 e 3
nos dois caminhos, stride 0, firstInstance zero e não zero e o alcance do buffer.
[tools/test_texture_trace.c](../tools/test_texture_trace.c) tem 32 verificações: residência que volta ao nível
anterior, aposentado e liberado, reenvio, crescimento da tabela, ordem das tabelas, janelas sem resolução e nomes de
formato. Os dois passam no PC (gcc com ASan e UBSan, WSL) e no Note (NDK clang, `/data/local/tmp`).
`test_writeback_policy` e `test_buffer_copy` também passam no Note. `tools/test_android_runtime.ps1` para antes,
em `test_nvn_lifetime`, que não linka (`tegra_layer_size` indefinido). Isso já acontece em `origin/main`: objects.c
e esse teste não mudaram.

## Ilha do Céu (15/12, segunda rodada)

Mesmo APK instrumentado (código final, md5 52d24641…), mesmas configurações, save da Grande Ilha do Céu
(`TOTK-saves/poco-seeds/seed-slot01-1102`, copiado para `files/seed-sky-1102` no Note). O jogo abre na frente do
Steward Construct, e os toques de carregamento (A no quadro 1300 e 1500) abrem a conversa com ele. Por isso k2 e k3 têm
a câmera da conversa, e não uma caminhada. A k5 fecha a conversa com B e anda (`MOVE` em
`tools/mali_ref_runs.sh`): o Link anda uns 15 s, cai da ilha e termina na tela de Game Over, mas a queda puxa
texturas novas da ilha inteira.

| Build e aparelho | Cena e variante | p50/p95/p99 ms | FPS mundo | CPU/GPU ms | Espera BC ms/quadro | BC vivo/pico MiB | Imagem e estabilidade |
|---|---|---|---|---|---|---|---|
| instrumentado · Note 12 · r32p1 | Ilha do Céu parado; `TEXTURE_TRACE=1` (k1) | 132,2/157,0/173,6 | 7,94 | — | 0 no mundo (6 no quadro ~115, 407 ms) | BC1→ASTC 225/515; BC4→R8 86/132; BC3→RGBA8 100/125; BC5→RG8 26/29; total vivo 862, pico 1351 | certa; 4 intervalos > 200 ms |
| instrumentado · r32p1 | conversa com a câmera girando; `TEXTURE_TRACE=1` + `VK_PROF=1` (k2) | 148,8/173,6/190,1 | 6,80 | thread de render: 126 ms em `backend exec`, dos quais 75 esperando a GPU (~51 ms de CPU) | 0 no mundo | BC1→ASTC 294/526; BC4→R8 95/135; BC3→RGBA8 138/138; BC5→RG8 28/28; total vivo 1026, pico 1336 | certa; 8 intervalos > 200 ms |
| instrumentado · MaliSX2 0.7.0 | idem k2; `TEXTURE_TRACE=1` (k3) | 115,7/132,2/132,3 | 8,60 (+26% sobre k2) | — | 0 no mundo (6 no quadro ~115, 226 ms) | BC1/BC3 nativos 171; BC4→R8 75/113; BC5→RG8 16/18; total vivo 615, pico 782 | 0 intervalos > 200 ms; a captura final mostra a câmera dentro de um objeto verde listrado, não investigado |
| instrumentado · r32p1 | parado na conversa; `GPUPROF_AT=2200` (k4) | 140,5/165,3/184,0 | 7,52 | GPU 137,1 ms no quadro 2200 (ociosa 0,4 ms) | — | — | certa |
| instrumentado · r32p1 | anda ~15 s e cai da ilha; `TEXTURE_TRACE=1` (k5) | 157,0/190,1/206,6 | 6,56 | — | 0 no mundo | BC1→ASTC 237/532; BC4→R8 88/135; BC3→RGBA8 104/136; BC5→RG8 27/27; total vivo 907, pico 1395 | certa até a queda; 28 intervalos > 200 ms |

**Conversão de texturas na CPU (driver do sistema, como qualquer Mali com driver da ARM).** Por janela de 2 s no
mundo: mediana de 0,85–1,6 ms por quadro, p90 de 3,2–5,8 ms e pior janela de 6,4–11,4 ms por quadro, quando a câmera
muda de lugar. Com o quadro em 125–175 ms, isso dá ~1% em média e no máximo ~8%. Na caminhada (k5), a média sobe para
1,8 ms por quadro, dos quais 1,15 ms são BC1 → ASTC; o pior nível foi de 9,1 ms (BC3 → RGBA8). No MaliSX2 (BC
nativo), mediana de 0,21 ms e pior janela de 2,0 ms. O upload total fica em 37–121 MB por janela de 2 s (média de 50–72). O
sintoma do G720 na Ilha do Céu em novembro (~5 fps, ~500 MB de upload por quadro) não aparece no Note, e a suspeita
de então (o atlas BC decodificado inteiro na CPU) não se confirma. A cópia de vértices da Ilha do Céu (2,5 GB a cada
2 s) foi corrigida em 21/11.

**BC shadows.** As mesmas 6 resoluções no quadro ~115 da abertura e nenhuma no mundo, parado, girando a câmera ou
andando: em cada execução, a única janela com resoluções é a da abertura.

**Residência.** No driver do sistema, BC ocupa 50–54% das texturas vivas na Ilha do Céu (437 de 862, 554 de 1026 e
455 de 907 MiB), mais que os 40% do save de 100%. Só a parte expandida (BC3 → RGBA8, BC4 → R8, BC5 → RG8) soma
212–260 MiB.

**GPU (k4).** 137,1 ms no quadro 2200: passes 80,7%, os dois grupos de G-buffer em 1600×896 34,9 ms (25%) e o upscale
FSR 1 15,2 ms (11%).

## Onde está o custo (M04)

No MaliSX2, o quadro do mundo leva ~140–150 ms e a GPU está ocupada praticamente o tempo todo: 147,5 ms no quadro
1800, com 0,1 ms ociosa. A divisão por categoria do GPUPROF fica assim (as linhas por passe são pouco confiáveis no
Mali; as somas por categoria valem):

| Categoria | ms | % |
|---|---|---|
| Passes | 122,0 | 82,7 |
| Upscale da cena 960×538 → 1920×1080 (FSR 1, as duas etapas) | 11,5 | 7,8 |
| Apresentação (FXAA 1920×1080) | 5,7 | 3,9 |
| Dispatches | 5,5 | 3,7 |
| Feedback | 2,7 | 1,9 |

Entre os passes, os dois grupos com 8 e 6 alvos de cor em 1600×896 (tamanho do jogo; a imagem real está a 50%) com
profundidade somam 45,4 ms (31%). Os passes só de profundidade (sombras) somam 11,7 ms e os passes em 1920×1080
R11G11B10, 10,9 ms. Pelo VK_PROF, todo quadro do mundo passa de 50 ms: a thread de render gasta uns 60 ms em CPU e
50–78 ms esperando a GPU. Upload de texturas (≤ 0,74 ms por quadro) e BC shadows (0 no mundo) não explicam o tempo
de quadro.

## Vértices estourados no MaliSX2 (15/12, tarde)

Sintoma: no MaliSX2 0.7.0, na Ilha do Céu, lâminas escuras gigantes atravessavam a tela perto do Construto e, com a
câmera perto, a tela ficava verde (execuções k3 e v1–v3). O usuário reconheceu as lâminas como partes das mãos dos
Construtos. No r32p1, no mesmo celular, isso não acontece.

Como a causa foi achada (cada linha é uma execução no Note):

| Teste | Resultado |
|---|---|
| APK base (origin/main) no MaliSX2 (v3) | lâmina igual: o bug não vem desta branch |
| `LARECOMP_FINITE_POSITION=1` (v2) | a lâmina muda de forma, mas não some: há posições NaN/Inf |
| `LARECOMP_TRSW=0` (v5) | igual: não são os interruptores IPA/VSTRIM |
| `LARECOMP_VK_API=1.1`, `LARECOMP_NO_EDS=1`, `LARECOMP_VK_INT32=1`, `LARECOMP_DEPTH_NONE=0` (w1–w4) | igual: não são caminhos do Vulkan 1.3 |
| Pick no pixel da lâmina (v4) | um draw do G-buffer (vs 247c83500, fs d3ba039fe49ba592): malha rígida, com o índice do osso em R8_UINT no byte 6 (stride 8, dentro do `w` RGBA16F da posição) e o atributo 9 sem formato |
| Dump de cbuf, vértices e índices no quadro 1700, MaliSX2 e r32p1 (v7, v8) | dados certos nos dois drivers: osso 60 em todos os vértices, matriz 60 dentro dos 3024 bytes do cb5, posições em torno de (9–10, 3–5, 1–3) |
| Shader trocado (`LARECOMP_SHADER_SUBST`), com o índice vindo de outro lugar: osso fixo, matriz fixa, `gl_InstanceIndex` e índice divergente de `gl_VertexIndex` (x2, x4, x7, x21) | a lâmina some em todos |
| Shader trocado, a6 lido e componente fixo (x11) | a lâmina volta: o valor do a6 vem errado da busca de vértices |
| a6 lido como R8G8 ou R8G8B8A8 (u2, u8) | igual: não é o formato |

**Causa.** Os atributos sem formato (aqui o a9) leem um stream constante (0, 0, 0, 1), e o runtime sempre punha esse
stream no binding 16. O MaliSX2 informa `maxVertexInputBindings` 16, o mínimo do Vulkan. Ou seja, o binding 16 não
existe nesse driver: o uso é inválido, e o driver lê errado outro atributo do mesmo draw. O r32p1 informa 32, por isso
nunca mostrou o bug. O Link e as outras malhas com esqueleto não têm atributo sem formato e saíam certas.

**Correção** (`exec.c`, `vk_zero_binding.h`). Onde o driver permite só 16 bindings, o stream constante vai para o
maior binding que os streams do draw deixam livre (15 no TOTK). A chave do pipeline guarda isso em `divisor[16]`, sem
campo novo, então os registros de prewarm continuam válidos. Com mais de 16 bindings, nada muda.
`LARECOMP_VK_ZERO_BINDING=16` volta ao comportamento antigo.

**Verificação:**
- MaliSX2 (z1 e z2, no mesmo percurso da v1, quadros 1650–2950): sem lâmina e sem tela verde, Construto igual ao do r32p1.
- r32p1 (z0): igual a antes.
- fps no MaliSX2: 7,91, contra 8,03 e 8,08 das execuções com o bug (dentro do ruído). A correção é de imagem, não de
  velocidade.
- Testes de CPU: `tools/test_vk_zero_binding.c`, 260 verificações.
- O APK com a lógica separada no cabeçalho (diag5) só foi compilado. O teste no celular foi feito com a mesma lógica
  escrita direto no `exec.c` (diag4).

**Alcance.** Vale para qualquer driver com 16 bindings. O MaliSX2 está confirmado. Outros drivers da ARM e o PanVK não
foram conferidos, mas a nova linha `[vk-cap] vertex input bindings` mostra o valor em cada log. O mesmo
`#define ZERO_BINDING 16` existe no LAS e no BOTW, e o BOTW no MaliSX2 mostrava geometria esticada.

## Outros testes de GPU (15/12, tarde)

| Teste | Driver | Resultado |
|---|---|---|
| Corte de passes longos (`LARECOMP_VK_SPLIT_US`), A/B no mesmo jogo (`LARECOMP_AB=97:split`), Ilha do Céu | r32p1 | +1,5% sem o corte (ruído) |
| Corte de passes longos, mesmo A/B | MaliSX2 | +0,1% |
| Render targets sem `MUTABLE_FORMAT` (`LARECOMP_VK_NO_MUTABLE=1`), a condição de AFBC nos drivers da ARM | r32p1 | 7,23 contra 7,37 fps; GPU no quadro 2200: 131 contra 144 ms, mas com contagens de passes diferentes. Sem ganho medido |

As linhas `[pace]` por quadro se perdem no logcat depois de ~3 minutos. O A/B foi medido pelas linhas `[vk]` a cada
2 s, atribuindo cada janela ao lado pelo número do quadro.

O repositório Rinto02/rise-of-the-tomb-raider-android-aot (MIT; mira o Adreno 825 e não testa Mali) foi lido em busca
de ideias para tiler. Situação de cada uma aqui:
- não cortar passes por tempo: medido acima, sem ganho;
- `STORE_OP_NONE` em profundidade só lida: já é nossa, no Vulkan 1.3;
- `LOAD_OP_DONT_CARE` em sobrescrita da tela inteira: medido em 12/12, dentro do ruído;
- layouts `GENERAL` nos attachments: no Mali, o AFBC depende das flags e do uso da imagem, não do layout, e tirar o
  `MUTABLE_FORMAT` não deu ganho.

## Itens do SwitchUNative (15/12, noite)

O repositório aidencantcode/SwitchUNative (MIT, fork do Peanuts Native, medido num Adreno 830) foi lido em busca de
correções que valessem aqui. A avaliação completa está em `docs/SWITCHUNATIVE-2026-12-15.md`, no checkout principal. O
binding do buffer zero deles (15 com 16 bindings) confirma a correção acima. Três itens viraram código nesta branch:

| Item | O que mudou | Padrão |
|---|---|---|
| Tabela de updates de uniform (`ubo_inline`) | Ela marca os blocos de 256 bytes de todo `nvnCommandBufferUpdateUniformBuffer` e nunca era esvaziada. Cheia, cada bloco novo percorria os 65.536 slots na thread do jogo. Agora para de receber blocos em 3/4: daí em diante todo bloco conta como marcado, ou seja, é copiado por draw, como já é o padrão. O log mostra a ocupação a partir de 4.096 blocos e quando enche (`vk/ubo_marks.h`) | ligado |
| Stride de cópia (linha e imagem) | Era um valor único para todos os command buffers, e o replay o carregava de uma lista para outra. Agora fica em cada command buffer (`NvnCmdBuf`) e vai gravado em cada cópia buffer↔textura, como no NVN. É o bug do PR #18 deles (texturas magenta no Sniper Elite 4) | ligado |
| Draws grandes que leem o próprio alvo de cor | `LARECOMP_FEEDBACK_SNAP_LARGE=1`: um draw com 256 ou mais vértices ou índices, que grava profundidade e amostra um alvo de cor que ele mesmo escreve, lê uma cópia feita antes dele, até 8 por quadro. Só vale onde os alvos são lidos no lugar. É a correção deles para os triângulos piscando no piso dos santuários (Turnip) | **desligado** (experimental) |

Testes no Note, Ilha do Céu, mesmo percurso da z2, `diag6.apk`:
- MaliSX2 (z3): 7,91 fps, igual à z2 (7,91). Imagem certa do quadro 1650 ao 2950.
- Nenhuma linha `uniform update marks` em 300 s: a tabela ficou abaixo de 4.096 blocos dos 49.152 permitidos. Neste
  percurso o risco não aparece; a trava é uma proteção para sessões longas.
- r32p1 (z4): 7,27 contra 7,39 da z0, em execuções curtas (34 janelas). Dentro do ruído.
- MaliSX2 com `LARECOMP_FEEDBACK_SNAP_LARGE=1` (z5): 8,02 contra 7,97 da z1, imagem igual. Ao ar livre não há draws desse
  tipo. O efeito nos santuários não foi visto: não há save dentro de um, e o sintoma deles é do Turnip.
- CPU: `tools/test_ubo_marks.c` (21 verificações) e os testes anteriores passam.

O LAS e o BOTW têm o mesmo stride global, e o BOTW tem a mesma tabela.

## M05 e M08: implementação (15/12, noite)

Os dois ficam desligados por padrão e só mudam algo com a variável ligada. A medição no aparelho está pendente:
memória, tempo de quadro e imagem.

### M05: texturas BC mantidas comprimidas

Formatos em ordem do M01, um interruptor por formato:

| Interruptor | Conversão | Tamanho em relação ao caminho atual | Onde vale |
|---|---|---|---|
| `LARECOMP_BC_EAC=1` | BC4 → EAC R11, BC5 → EAC RG11 (UNORM e SNORM) | metade (8/16 bytes por bloco, como o BC) | toda Mali, inclusive no MaliSX2 (que expande BC4/BC5) |
| `LARECOMP_BC3_ASTC=1` | BC3 → ASTC 4×4 (UNORM e sRGB) | um quarto | Mali sem BC3 nativo (r32p1, G720 r49p1); o MaliSX2 já amostra BC3 |

Regras comuns:
- Só entram texturas 2D, 2D array, cubo e retângulo, sem multisample e sem a flag de imagem (0x4). As 3D (o volume
  de ruído que o jogo desenha) continuam expandidas.
- O driver tem que amostrar o formato e aceitá-lo como destino de cópia. Sem isso, fica o caminho de antes, e o log
  diz qual.
- O caminho dos BC shadows (texturas BC em que a GPU desenha) passa pela mesma função de envio, então também recebe
  blocos convertidos.
- Views com sinal ou sRGB diferente usam o formato equivalente da mesma classe. Uma view de outra classe usa o formato
  da própria imagem.
- O BC1 → ASTC de antes não mudou.

**BC4/BC5 → EAC** (`runtime/nvn/bc_eac.c`):
- A paleta de 8 valores do BC4 é reajustada às tabelas fixas do EAC por mínimos quadrados, em cache por
  (r0, r1, tipo de bloco).
- O tipo de bloco distingue: rampa de 8, só os dois extremos, rampa de 6 com ou sem os valores 0/255.
- Cada bloco custa uma consulta e a troca dos 16 índices.

Erro contra a decodificação exata do BC4, em passos de 255 (sinal: de 127), em `tests/test_bc_eac.c`:

| Blocos | EAC médio / máximo | R8 de hoje médio / máximo |
|---|---|---|
| planos | 0,03 / 0,06 | 0 / 0 |
| máscaras 0/255 | 0 / 0 | 0 / 0 |
| dois valores (bordas) | 0,29 / 1,62 | 0 / 0 |
| gradientes | 1,04 / 6,34 | 0,17 / 0,43 |
| ruído | 1,20 / 6,42 | 0,17 / 0,43 |

Sobre esses números:
- Rampas de 8 valores ficam com ~1,9 de erro RMS. A busca exaustiva dá o mesmo (1.814 contra 1.819 de erro
  quadrático), então é o limite do formato, não da busca.
- Para dois valores, o pior caso coincide com o da busca exaustiva (1,37 RMS).
- O sinal tem os mesmos números.
- Velocidade no PC (WSL sob carga): ~9 M blocos/s com a paleta em cache; ~13 µs por paleta nova. A decodificação para
  R8 ficou em ~25–40 ns por bloco na mesma máquina, contra ~75 ns do EAC.

**BC3 → ASTC 4×4** (`runtime/nvn/bc3_astc.c`, `tests/test_bc3_astc.c`):
- Codificação: plano duplo (alfa no segundo), RGBA direto (CEM 12), 4 níveis de peso nos dois planos e endpoints em
  QUANT_48. Conferido com `astc.c` (bit a bit igual ao decodificador da ARM): 0 blocos rejeitados em 80.006
  verificações.
- Cor: média 0,9–1,25, máximo 5.
- Alfa: exato em blocos opacos e em máscaras 0/255. Em alfa liso fica com média ~9 e máximo 43 (4 níveis por bloco no
  lugar de 8).
- Velocidade: ~3 M blocos/s, 10× mais lento que o BC1 → ASTC.
- É a conversão com mais perda: precisa de conferência visual antes de qualquer uso.

### M08: divisor de instâncias sem extensão

`LARECOMP_VK_DIVISOR_EXPAND=1` vale para um stream que pede divisor n > 1 num driver sem a extensão (`vk_divisor_map`
deu 1):
- O stream é copiado por draw para um buffer em que o elemento base + i guarda o elemento base + i/n do original.
  Elementos depois do tamanho ligado ficam zero. A cópia é ligada com divisor 1.
- A regra é a do Vulkan e do GL: o firstInstance não é dividido.
- O limite por draw é de 4 MiB.

O cálculo do alcance com divisor também foi corrigido para essa regra. Antes, ele dividia o firstInstance e
subestimava o alcance quando o firstInstance não era zero. Isso só importa com divisor acima de 1, que o TOTK não pediu
em nenhuma cena medida.

`tools/test_vk_divisor.c` tem agora 868 verificações:
- n de 1 a 5;
- firstInstance 0, 3, 6 e 9;
- stream curto (zeros e elemento pela metade);
- nada escrito antes do firstInstance;
- o alcance igual ao maior elemento lido.

O M08 não foi testado no jogo: não há caso, e a linha `[vk] divisors` passou a contar os streams expandidos.

### M05 no POCO (Adreno 830, Turnip V37, sem BC forçado), 15/12 17:53–18:03

Três execuções de 150 s com `diag7.apk`, cópias do seed-100pct-1102 a 50%. Todas ficaram em ~30 fps (o teto). Execuções:
- p0: `LARECOMP_NO_BC=1`, o caminho do Mali;
- p1: p0 com `LARECOMP_BC_EAC=1` e `LARECOMP_BC3_ASTC=1`;
- p2: o BC nativo, como referência.

| | p0 (sem BC) | p1 (EAC + ASTC) |
|---|---|---|
| texturas vivas no fim / pico | 915,3 / 1269,2 MiB | 886,6 / 1237,3 MiB (−29 / −32 MiB, −3%) |
| BC4 | 174 imagens em R8, 90,1 MiB | 72 em EAC (21,4 MiB) + 102 ainda em R8 (50,7 MiB) |
| BC3 sRGB | 32 imagens em RGBA8, 24,0 MiB | em ASTC (fora das 12 maiores linhas da tabela) |
| CPU de decodificação BC no total | 886 ms | 1403 ms (+58%) |
| BC4 por bloco | 10 ns | 45 ns; pior nível 133 ms (contra 10 ms) |
| BC5 por bloco | 57 ns | 172 ns |
| BC3 sRGB por bloco | 38 ns | 75 ns |
| paletas EAC ajustadas | — | 39.709 |

Observações:
- O ganho de memória foi pequeno nesta cena: 102 das 174 imagens BC4 (56% dos bytes) ficaram fora pela regra conservadora (flag de imagem 0x4 ou 3D).
- O custo de CPU vem das paletas novas: cada (r0, r1, tipo) é ajustado uma vez. O pior caso foi um nível de 133 ms durante o carregamento, um travamento visível se acontecer andando. No Note, a CPU levou 57 µs por paleta em blocos aleatórios (`tests/test_bc_eac.c`), contra ~13 µs no PC.
- Imagem: no fim de cada execução, nenhum artefato de textura aparente em quadros inteiros e recortes ampliados (morro, chão, estrutura, tenda). O que mudou entre p1 e p0/p2 vem do mundo: grama deitada pelo vento e uma sombra de nuvem sobre a tenda. A poça perto da estrutura está nas três. A cena é enevoada e o teste não é controlado: as capturas por quadro (`LARECOMP_SHOT_AT`) ficam em `files/build/frames`, que o app cria com 0750 e que o adb não lê.

### Correções da revisão (15/12, noite, `diag8.apk`)

Uma revisão independente do código do M05 e do M08 achou problemas que só aparecem com as opções ligadas. Corrigidos:
- **Cópia de textura para dentro de uma BC mantida em blocos** (`exec.c`, `copy_texture`): formatos diferentes caíam em `vkCmdBlitImage`, que não pode escrever em ASTC/EAC. Agora o destino em blocos só recebe uma cópia sem escala de outra textura do mesmo tipo (EAC R11, EAC RG11 ou ASTC 4×4). Os offsets têm de ficar em borda de bloco e a extensão em blocos inteiros, ou chegar à borda das duas imagens. Qualquer outro caso fica de fora e é logado (`[copytex] copy into a BC texture kept as blocks left out`). O BC1 → ASTC de antes também passa por essa regra.
- **Alvo de render sem imagem shadow**: uma textura em blocos sem shadow não é mais ligada como attachment. Ela fica de fora e é logada.
- **Cache de texturas** (`LARECOMP_TEX_CACHE_MB`): BC com a flag de imagem não entra mais no cache. Assim uma imagem expandida e uma em blocos nunca se trocam.
- **M08, dados da GPU**: a expansão lê a memória pela CPU. Agora ela não acontece quando o stream tem cópia de buffer da GPU pendente (`bcopy_pending`), foi gravado por shader (`gres_vertex`) ou é lido direto do heap fora do modo cópia. Nesses casos fica a aproximação, com log.
- **M08, máscara velha**: o divisor pedido vem da chave do pipeline ligado (`pp->k`), não da última chave montada.
- **M08, folga**: o buffer expandido tem 256 bytes de zeros a mais, como o "need" do caminho normal. Stream com tamanho 0 não é expandido.

Não corrigidos (anotados):
- cópias buffer ↔ textura de BC copiam blocos crus sem converter, como antes;
- um driver com a KHR e `supportsNonZeroFirstInstance` falso só é logado.

### M05 no Note (Mali-G68 MC4), 15/12 18:34–19:36

Execuções com `diag8.apk`, `wt_base.ini` e cópias dos saves (`tools/mali_ref_runs.sh`):
- save de 100% (seed-100pct-1102), 200 s parado: n0 base e n1 EAC + ASTC no r32p1; m0 e m1 no MaliSX2, onde só o EAC
  age (lá o BC3 é nativo);
- Ilha do Céu andando (seed-sky-1102, a rota do M04), r32p1: k0, k2 e k6 base; k1 e k3 EAC + ASTC; k4 só EAC; k5 só
  ASTC;
- e9: `diag9.apk`, igual a n1 mais um log com o motivo de cada BC que ficou expandida.

Memória das texturas (média das residências dos últimos ~40 s; "linhas BC3/4/5" soma as imagens que vêm de BC3, BC4 e
BC5, expandidas ou em blocos):

| | base | com a opção | diferença |
|---|---|---|---|
| r32p1, 100%: linhas BC3/4/5 | 138,0 MiB | 100,4 MiB | −38 MiB |
| r32p1, 100%: texturas vivas / pico | 1041,7 / 1308,6 MiB | 993,5 / 1252,0 MiB | −48 / −57 MiB (−5%) |
| MaliSX2, 100%: linhas BC4/5 | 84,8 MiB | 65,7 MiB | −19 MiB |
| MaliSX2, 100%: texturas vivas / pico | 623,6 / 744,7 MiB | 603,9 / 728,0 MiB | −20 / −17 MiB (−3%) |
| r32p1, Ilha: linhas BC3/4/5 | 214,9–228,8 MiB (3 execuções) | 77,0 e 100,2 MiB | −125 a −150 MiB |
| r32p1, Ilha: só EAC (k4) / só ASTC (k5) | | 121,4 / 137,5 MiB | ~−100 / ~−85 MiB |
| r32p1, Ilha: texturas vivas | 919,8–1004,7 MiB | 772,0–772,9 MiB | ~−170 MiB (−18%; parte é streaming) |

O pico na Ilha quase não mudou (1266–1362 MiB em todas): ele vem do carregamento, onde pesam mais o BC1 → ASTC e as
texturas nativas.

No save de 100% a economia (38 MiB) ficou abaixo da estimativa (~110 MiB) por causa das BC que a regra conservadora
deixa de fora. O log da e9 mostrou 32 delas:
- 6 volumes 3D BC4 (32³ e 64³);
- 26 com a flag de imagem 0x4, entre elas três BC4 de 3686×3686, BC4 de 1024², BC3 sRGB de 512² e 1024², BC3 UNORM de
  2000×1600 e BC5 de 256² e 512².

Nenhuma textura é criada com uso de storage (a flag não acrescenta isso). Mas não foi conferido se essas texturas
recebem escrita da GPU no mundo, e tirar a regra pede essa conferência antes.

fps no mundo, pelas linhas `[vk]`. No save de 100%: do quadro 1450 até o fim. Na Ilha: quadros 1420–1950, antes do
Game Over em que a rota termina em todas as execuções.

| | base | com a opção |
|---|---|---|
| r32p1, 100% | 5,87 | 5,70 |
| MaliSX2, 100% | 6,64 | 6,61 |
| r32p1, Ilha | 7,28 / 7,48 / 6,99 | EAC + ASTC 6,72 / 6,75; só EAC 7,33; só ASTC 7,68 |

Nenhum ganho de fps. As duas execuções com as duas opções ficaram abaixo das três de base, mas cada opção sozinha não
ficou, e as próprias execuções de base variam 7% entre si. Uma perda não ficou provada nem descartada: entre execuções
separadas o Note não distingue diferenças abaixo de ~8% (como já visto em 30/11).

CPU (upload no mundo, por quadro):
- no save de 100%, r32p1 0,63 → 0,66 ms e MaliSX2 0,11 → 0,53 ms (as paletas EAC);
- na Ilha varia com o streaming: base 1,8–3,1 ms, com as opções 1,0–4,0 ms.

O custo que aparece são os níveis lentos na primeira vez que uma paleta EAC é ajustada: até 75–87 ms no BC4 e 16–47 ms
no BC5 no r32p1, e 103 ms no MaliSX2. No BC3 → ASTC, 25–29 ms. Sem as opções, o pior nível ficou em ≤ 11 ms. Andando por
uma área nova, isso é um travamento visível.

Imagem: capturas a cada 100 quadros (no Note o adb lê `files/build/frames`). As execuções não são iguais quadro a
quadro (nuvens, vento, relógio do jogo ~1 s fora), então a comparação é visual. Quadros inteiros e recortes ampliados
(estrutura zonai, relevo ao longe, Link e escudo, grama) não mostram nenhum artefato de textura, no r32p1 nem no MaliSX2.

Fora do M05, vistos nessas execuções:
- e9 teve um quadro de 20,5 s no carregamento: `compile 39 (waited 19768ms)`, o compilador de shaders do r32p1 (o
  travamento conhecido do #141). Nas outras execuções, o pior quadro do carregamento ficou em 1,2–2,9 s.
- O aviso do MIUI "An error occurred in TOTKDroid. Close this app now?" apareceu no carregamento da Ilha em k1, k2, k3
  e e9 (k2 é base), como em 12/12 em execuções sem mudança. Não vem do M05. Os avisos foram fechados depois das
  execuções.
- O r32p1 do G68 tem `VK_EXT_astc_decode_mode` (`cmd gpu vkjson`), e o runtime não usa. A extensão deixa
  decodificar ASTC LDR em unorm8, que ocupa menos cache de textura.
  - Com certeza alcança as ASTC UNORM: o BC1 UNORM → ASTC 4×4 (76 MiB vivos na Ilha) e, com o M05, o BC3 UNORM.
  - O efeito nas sRGB (a maior parte: BC1 sRGB → ASTC e as nativas 8×8) fica a conferir na especificação.
  - Não testado. O ganho esperado é pequeno e ficaria dentro do ruído entre execuções no Note.

## Santuário, M09, aquecimento do EAC e protocolo do M04 (15/12, noite)

APKs de teste: `diag10` (interruptor `fbnobreak` do M09, linha `[vk-cap] target feedback`, log `[bcwrite]`,
aquecimento das paletas EAC sem sinal), `diag11` (aquecimento também das paletas com sinal), `diag12`/`diag13` (log
`[break]` e interruptor `dcopy`, abaixo). Saves: o usuário salvou dentro de um santuário a partir de uma cópia do save
de 100% (POCO, slot_01, 20:20); esse save virou a semente `seed-shrine-1215` dos dois celulares.

A primeira cópia dessa semente no Note perdeu 7 dos 136 arquivos, entre eles o `caption.sav` de cada slot. O `adb push`
dentro de um `while read` consome a entrada do laço. Por isso s1–s3 abriram um jogo novo (a caverna do início) e
foram refeitas como r1–r3. O script passou a usar `adb push … </dev/null`.

### M09: fim de pass contra leitura no lugar

Nas Mali, um draw que lê um alvo que o seu próprio pass escreveu termina o pass antes (`resolve_feedback`). Medido com
A/B dentro da execução (`LARECOMP_AB=60:<interruptor>`, trechos alternados de 60 quadros, `abvk2.py`).
`fbnobreak` lê no lugar sem terminar o pass. Isso é inseguro (a leitura fica indefinida no Vulkan) e serve só para
medir o custo. `copy` usa cópias no lugar das leituras.

| Cena | Driver | Fins de pass por quadro | `fbnobreak` | `copy` |
|---|---|---|---|---|
| Ilha do Céu andando | r32p1 | 13,9 | −2,2% | — |
| Ilha do Céu andando | MaliSX2 | 14,2 | +1,8% | — |
| save de 100%, parado | r32p1 | 10,0 | +4,6% | −6,0% (42 cópias por quadro) |
| caverna do início (s1, s2) | r32p1 | 2,9 | +1,8% | −3,2% |
| **santuário** (r2) | r32p1 | **194–224** | **+73% (4,11 → 7,11 fps)** | — |
| santuário (r1, r3, com capturas) | r32p1 / MaliSX2 | 194 / 177 | — | −32% / −70% (559 / 763 cópias por quadro) |

- No mundo, os ~10–14 fins de pass por quadro não custam nada mensurável.
- **No santuário eles custam ~42% do quadro no r32p1.** Na execução r2, as janelas de 2 s alternam 3,9 e 7,1 fps
  conforme o trecho.
- Cópias no lugar dos fins de pass são piores ainda. Isso confirma a escolha de 20/11 (#73).
- As execuções com capturas a cada 30 quadros (r1, r3) ficaram lentas pelas próprias capturas, com poucas janelas
  por lado. O sinal das cópias é claro, mas o número é aproximado.

A linha nova `[vk-cap] target feedback` mostra o que cada driver oferece para ler um alvo sem terminar o pass:
- r32p1 (G68): nenhuma das extensões (feedback-loop layout, rasterization-order access, dynamic rendering local read,
  shader tile image); tem `VK_EXT_astc_decode_mode`;
- MaliSX2 0.7.0 (r44p1): rasterization-order access (EXT e ARM) e dynamic rendering local read, sem feedback-loop
  layout e sem astc_decode_mode;
- Turnip V37 (Adreno 830): feedback-loop layout e o resto, menos shader tile image.

No Note, o chão do santuário sai limpo com os fins de pass (n1) e com `LARECOMP_FEEDBACK_SNAP_LARGE=1` (n2).

De onde vêm os fins de pass do santuário (`diag13`, `LARECOMP_BREAK_TRACE=1`):
- vêm quase todos de dois shaders de fragmento, `def842899cdd52aa` (draws de 6–36 índices, decalques) e
  `ae75baa5eb9fddf8` (24 a ~16.700 índices);
- os dois leem o alvo de cor 3 (1600×896, formato NVN 0x25) que um draw anterior do mesmo pass escreveu;
- mais raros: `b7648c734a55726f` e `4ffa981dc072b2da` (também cor 3) e `a54b7b06674b3d27` (cor 0);
- nenhum vem da profundidade;
- no POCO (Turnip) são os mesmos shaders e o mesmo alvo.

O interruptor `dcopy` (profundidade copiada em vez de terminar o pass, a regra fora da Mali) deu −6,6% no MaliSX2
(d2). A regra da Mali para a profundidade fica como está. A d1 (r32p1) caiu aos 78 s, no carregamento, dentro do
compilador de shaders do driver (`libGLES_mali.so`, `cmpbe_v2_compile_multiple_shaders`). Não foi no código novo; é
da mesma família das paradas do #141.

Com as mesmas configurações (`wt_base.ini` e `pic_base.ini` diferem só no contador de fps e nos controles de toque) e
no mesmo santuário, o Note contou ~11.400 draws por quadro e o POCO ~1.800, com os fins de pass na mesma proporção
(~248 contra ~33 por quadro). **Isso era a câmera, não a Mali** (16/12): as duas execuções giravam a câmera por 60
quadros (`RSTICK_RIGHT:60`), o que dura ~12 s a 5 fps e ~2 s a 30 fps, e cada uma terminava olhando para outro
lado. Sem girar, o POCO conta ~12.300 draws por quadro no santuário (u1: 737.691 em 2 s a 30 fps) e o Note ~12.000
(g1, h1). O caminho da Mali não multiplica draws.

### M09: barreira dentro do pass e leitura como input attachment (16/12)

Na execução sem girar (g1, MaliSX2), quase todos os fins de pass do santuário vêm do `def842899cdd52aa` (126 por
quadro) e do `ae75baa5eb9fddf8` (122). O GLSL dos dois (`LARECOMP_DUMP_FS`) lê o alvo 3 no **próprio pixel**: a
coordenada é a posição projetada do fragmento (`v6.xy / v6.w`), e os valores lidos entram numa mistura manual com o
decalque, que é escrita de volta no mesmo alvo (`c3`). É uma mistura programável. Entre um decalque e o
próximo algo invalida a leitura anterior (uma barreira do jogo ou um draw que escreve o alvo sem lê-lo; não foi
separado), por isso há um fim de pass por decalque.

O interruptor novo `fbbar` (`diag14`) troca o fim de pass por uma barreira por região dentro do pass, a mesma da
auto-dependência que o render pass já tem. A leitura continua sendo de textura e continua indefinida. O que se mede é o
custo da barreira:

| Execução | Driver | Sem `fbbar` | Com `fbbar` | Diferença | Fins de pass por quadro |
|---|---|---|---|---|---|
| b1 | r32p1 | 4,28 fps | 7,44 fps | **+73,6%** | 214,6 → 0 |
| b2 | MaliSX2 | 5,59 fps | 8,31 fps | **+48,7%** | 218,4 → 0 |

- A barreira por região quase não custa nada na Mali: o ganho é o mesmo do `fbnobreak` (+73%), que não põe barreira
  nenhuma.
- Os passes por quadro caem de ~370 para ~162.
- Isso mostra o caminho certo: ler o alvo como **input attachment** (`subpassLoad`) no mesmo subpass, depois dessa
  barreira. É Vulkan 1.0 e funciona no r32p1, que não tem nenhuma das extensões de leitura no lugar. A Mali lê o pixel
  do próprio tile.
- Implementado como `LARECOMP_FEEDBACK_INPUT_ATT=1`, desligado por padrão (seção a seguir).

Perfis de um quadro sem girar a câmera (`LARECOMP_GPUPROF_AT`): h1 no Note (r32p1) e u1 no POCO (Turnip),
guardados em `note10/out/h1` e `poco14/out/u1` para comparar passe a passe.

### M09: leitura como input attachment (`LARECOMP_FEEDBACK_INPUT_ATT=1`, 16/12)

Experimental e desligada por padrão. Só age com render passes clássicos (sem dynamic rendering), isto é, na Mali;
no Turnip não faz nada.

Como funciona:
- onde `resolve_feedback` terminaria o pass porque um shader de fragmento lê um alvo de cor que o pass já
  escreveu, o draw recebe uma **variante** do programa;
- a variante tem o GLSL reescrito (`glsl_input_att.h`): `uniform sampler2D tN` vira
  `subpassInput tN` com `input_attachment_index` = o alvo, e cada `texture(tN, ...)` vira `subpassLoad(tN)`;
- antes do draw vai uma barreira por região (`COLOR_ATTACHMENT_WRITE` → `INPUT_ATTACHMENT_READ`), dentro do pass;
- os render passes do jogo (e os de compatibilidade das pipelines do jogo) declaram cada alvo de cor também como input
  attachment, em layout GENERAL; os da swapchain não;
- a variante é traduzida e compilada em segundo plano (sem `.smeta`, sem prewarm); até ficar pronta, o pass termina
  como antes;
- a variante pega até 4 alvos por draw; recusa profundidade, estágio de vértice, textura que não é 2D simples e
  qualquer outro uso de `tN` (`textureLod`, `texelFetch`...): nesses casos o pass termina como antes, com uma linha
  no log;
- depois que um draw do pass leu um alvo pela variante, uma leitura amostrada desse alvo no mesmo pass termina o pass
  (a memória não tem as escritas do pass).

Resultado no santuário (Note, `LARECOMP_AB=60:inatt`, câmera girando como em b1/b2):

| Execução | APK | Driver | Sem | Com | Diferença | Fins de pass por quadro |
|---|---|---|---|---|---|---|
| i1 | diag15 (até 2 alvos) | r32p1 | 4,33 fps | 5,16 fps | +19,4% | 215,6 → 117,0 |
| i2 | diag15 | MaliSX2 | 5,22 fps | 5,54 fps | +6,1% | 217,5 → 116,6 |
| **i3** | **diag16** (até 4 alvos) | **r32p1** | **4,11 fps** | **7,24 fps** | **+76,2%** | **227,9 → 2,0** |
| **i4** | **diag16** | **MaliSX2** | **5,59 fps** | **7,68 fps** | **+37,4%** | **217,1 → 2,0** |

- Na diag15 o decalque `def842899cdd52aa` lia 3 alvos do pass (1, 3 e 5) e ficava sem variante; a diag16 aceita até 4.
- Com a câmera parada (v2, capturas a cada 100 quadros), 7,0 fps contra 3,9 sem a opção (v0).
- Imagem: as capturas de v0 (sem) e v1/v2 (com) nos quadros 1300–1600 diferem em 0,1–2% dos pixels, a mesma ordem da
  diferença entre duas execuções sem a opção (animação e névoa). Lado a lado não se vê diferença no chão nem nos
  decalques.
- Uns 6 shaders raros são recusados (`t2 is used other than as texture(t2, ...)`) e um lê a profundidade: sobram ~2 fins
  de pass por quadro.
- Com a opção desligada (d0, diag16, r32p1), tudo como antes: 3,9 fps e os mesmos ~215 fins de pass por quadro.
- Correção no caminho: na diag15 as pipelines da apresentação eram feitas contra um render pass de compatibilidade com
  input attachments, e os passes da swapchain (COLOR_ATTACHMENT_OPTIMAL) não os têm. Pela especificação isso é
  incompatível; a Mali não reclamou. A diag16 separa os dois (`vk_rp_compat_ex` / `vk_begin_rendering_ex`).

Limites:
- A reescrita supõe que o shader lê o **próprio pixel**. Os shaders que ganharam variante no santuário leem pela
  posição projetada do fragmento. Outro shader que lesse um alvo do próprio pass em outra coordenada (um desfoque, por
  exemplo) ficaria errado com a opção ligada. O log lista cada variante criada (`a variant reading ...`).
- Dentro de um mesmo draw, triângulos que se sobrepõem não têm ordem garantida na leitura sem
  `VK_EXT_rasterization_order_attachment_access` (o MaliSX2 tem; não é usada). Na prática a Mali ordena.
- Só o santuário havia sido medido inicialmente; em 16/12 à tarde a validação foi estendida para **Mundo**, **Ilha do
  Céu**, **Profundezas** (Note, `diag16`, câmera parada no A/B `LARECOMP_AB=60:inatt`) e **POCO** (Turnip V37):

| Execução | Cena | Driver | Sem | Com | Diferença | Fins de pass por quadro |
|---|---|---|---|---|---|---|
| `m09_w_ab_sys` | Mundo (`seed-100pct-1102`) | r32p1 | 5,68 fps | 5,83 fps | +2,7% | 9,6 → 3,3 |
| `m09_sky_ab_sys` | Ilha do Céu (`seed-sky-1102`) | r32p1 | 6,81 fps | 7,07 fps | +3,7% | 9,3 → 2,9 |
| `m09_dep_ab_sys` | Profundezas (`seed-depths-1113`) | r32p1 | 9,58 fps | 9,50 fps | −0,9% | 3,0 → 2,0 |
| `m09_dep_ab_sx2` | Profundezas (`seed-depths-1113`) | MaliSX2 | 9,83 fps | 9,40 fps | −4,4% | 3,0 → 2,0 |

- **Protocolo M04 no Mundo com a opção (`m09_w_prot_sys`, r32p1, 240 s):** giro de câmera, mapa (MINUS), inventário
  (PLUS) e 3 ciclos da cortina de notificações aos 195 s; 5,9 fps, sem recriação de swapchain e sem erros.
- **Imagens (`m09_w_prot_sys`, `m09_sky_img_sys`, `m09_dep_img_sys`):** Mundo, mapa, inventário (fundo borrado),
  Jardim do Tempo na Ilha do Céu e Profundezas renderizaram limpos, sem artefatos.
- **Rodada longa de 20 min com a opção (`m09_l20_sys`, r32p1, 1260 s, `L20MOVE`, 8.643 quadros, 39 variantes):**
  - 2–4 min: 6,24 fps (pior quadro 433 ms);
  - 4–22 min, de 2 em 2 min: 6,17–6,70 fps, pior quadro 180–313 ms (180–198 ms nos últimos 12 min);
  - `gpu mem` estabilizada em 2144 MB, sem crescimento, sem crash e sem recriação de swapchain (mesma parada de 20,8 s
    no carregamento inicial pelo compilador do r32p1, #141, já vista na L20 base).
- **Verificação estática de UV (análise dos `.glsl` despejados):** todos os decalques aceitos no santuário
  (`def842899cdd52aa`, `ae75baa5eb9fddf8`, `4ffa981dc072b2da`, `b7648c734a55726f`) calculam a coordenada como
  `v6.xy * (1.0 / v6.w)` (varying projetado vindo do vertex shader, não `gl_FragCoord.xy`). Provar "próprio pixel"
  estaticamente exigiria cruzar fluxo de dados entre VS e FS; sem isso, a opção permanece experimental e desligada por
  padrão até validação em outras GPUs Mali (logs de jogadores).
- **POCO (Turnip V37, `poco15/w1`, `diag16` com os padrões, santuário, 150 s):** 30,0 fps estáveis, 0 skipped, sem
  erros (opção desligada por padrão e sem efeito com dynamic rendering).

### Blocos escuros no chão do santuário (Adreno, Turnip)

No POCO (Turnip V37, 50%, 150 s, 6 capturas por execução a partir da semente do santuário):

| Execução | Blocos escuros | Cópias por 2 s |
|---|---|---|
| b0: BC nativo (o caminho normal do POCO) | 6 de 6 capturas | 183 |
| b1: `LARECOMP_NO_BC=1` | 6 de 6 | 183 |
| b2: NO_BC + `LARECOMP_FEEDBACK_SNAP_LARGE=1` | **0 de 6** | 540 (~6 a mais por quadro) |
| b3: NO_BC + `LARECOMP_FEEDBACK_COPY=1` | 0 (outro ângulo) | 28000, 3,8 fps |

- Os blocos aparecem no caminho normal do Turnip e não vêm do M05.
- `LARECOMP_FEEDBACK_SNAP_LARGE` (diag6) os tira com ~6 cópias a mais por quadro. Medido a **60 fps forçado** no POCO
  (Turnip V37, `snapl60`, A/B na mesma execução `LARECOMP_AB=150:snapl`, 180 s, santuário): **49,39 → 49,30 fps (−0,2%)**,
  `fbcopy` 3,0 → 9,0 por quadro — custo dentro do ruído.
- É o que o comentário da opção descrevia no SwitchUNative e ainda não tinha sido visto no TOTKDroid. É candidato
  ao #170.
- **Ligada por padrão no Turnip (16/12, `diag21`):** via `g_vk.is_turnip` (`VK_DRIVER_ID_MESA_TURNIP`). Conferida no
  POCO Turnip V37 sem nenhuma variável (`snapl_def`, santuário, 120 s): log `Turnip default`, captura `end.png` limpa
  (0 blocos escuros). `LARECOMP_FEEDBACK_SNAP_LARGE=0` volta ao comportamento anterior; em outros drivers segue
  desligada por padrão.
- No Note não aparecem, porque a Mali termina o pass antes dessas leituras (a seção acima).

### `VK_EXT_astc_decode_mode` (descartado, 16/12)

Testado no Note (r32p1, que anuncia a extensão) decodificando todos os 14 formatos ASTC UNORM para `VK_FORMAT_R8G8B8A8_UNORM`
em 2+2 execuções alternadas de 180 s na Ilha do Céu (`seed-sky-1102`, câmera parada):
- base: **9,06** e **8,83 fps** (média **8,95 fps**);
- `R8G8B8A8_UNORM`: **9,18** e **8,65 fps** (média **8,92 fps**, **−0,3%**, dentro do ruído).

Sem ganho mensurável: descartado (código não mantido).

### Aquecimento das paletas EAC (M05)

As paletas que o BC4/BC5 → EAC ajusta na primeira vez agora são calculadas numa thread em nice 10 assim que a opção é
ligada. As duas tabelas (295.552 paletas sem sinal e 295.557 com sinal) ficam gravadas em `cache/bc_eac_unorm.bin` e
`cache/bc_eac_snorm.bin` (4 MiB cada, com versão e checksum). Nas execuções seguintes, as tabelas são lidas desses
arquivos.

- PC: 591.109 paletas em 14,6 s; `tests/test_bc_eac.c` 43 verificações, 0 falhas (saída igual à do ajuste sob
  demanda, tabelas inteiras, ida e volta do arquivo, arquivos com e sem sinal não trocáveis).
- POCO (`NO_BC=1`): só a tabela sem sinal em ~35 s. A Ilha do Céu tem BC5 SNORM, que ainda ajustou 4.955 paletas
  sob demanda (um nível de 31 ms). Daí a tabela com sinal no `diag11`.
- Note, r32p1, Ilha do Céu andando (w1: tabelas calculadas; w2: lidas dos arquivos):

| | antes (k1, sem aquecimento) | w1 | w2 |
|---|---|---|---|
| paletas ajustadas sob demanda | todas | 1 | < 1024 (sem linha no log) |
| CPU total do EAC no envio | 3.095 ms | 698 ms | 478 ms |
| piores níveis | 1468, 115, 75, 61, 55, 43 ms | 159, 38 ms, depois ≤ 7 ms | 191, 54 ms, depois ≤ 7 ms |

  - No w1, as duas tabelas ficaram prontas em ~67 s, durante o carregamento.
  - Os dois níveis lentos que sobram (texturas grandes) vêm da codificação, não da paleta.

### M05 no santuário (Note, r32p1)

| | s4 base | s5 EAC + ASTC |
|---|---|---|
| texturas vivas / pico | 960,3 / 998,1 MiB | 891,7 / 987,5 MiB (**−69 MiB, −7%**) |
| fps no santuário (com trace e capturas) | 3,82 | 3,80 |
| pior nível do EAC no envio | — | 1,43 ms (paletas lidas do arquivo) |

A imagem é igual (recortes 1:1 do quadro 1700; a diferença média de 4–5 vem das partículas).

`[bcwrite]`: nenhuma cópia da GPU para dentro de textura BC em 19 execuções (mundo, Ilha do Céu, santuário, save de
100%, nos dois celulares). A única escrita da GPU em textura BC continua a mesma de antes: as 6 resoluções de shadow do
carregamento (BC4, 351 camadas, ~400 ms), com e sem M05.

**M05 com flag `0x4` liberada (`LARECOMP_BC_KEEP_FLAG4=1`, experimental, desligada por padrão, 16/12):**
Na Ilha do Céu (`seed-sky-1102`, r32p1, `diag18`, 180 s cada, com `LARECOMP_BC_EAC=1;LARECOMP_BC3_ASTC=1;LARECOMP_TEXTURE_TRACE=1`):

| | `m05_f4_off` (flag 0x4 decodificada) | `m05_f4_on` (`LARECOMP_BC_KEEP_FLAG4=1`) |
|---|---|---|
| pico de texturas (`[texture-trace]`) | 1314,2 MiB | **1102,9 MiB (−211,3 MiB)** |
| `gpu mem` máximo | 2400 MB | **2144 MB (−256 MB)** |
| `bc-expand` no trace | 41,36 MiB live (96,87 MiB pico) BC4 + 18,49 MiB BC3 | **0** |
| texturas BC deixadas decodificadas | 32 | **6** (só os 6 volumes 3D) |
| `[bcwrite]` | 0 | 0 |

Imagem conferida em `frame_01300`–`01500` (Jardim do Tempo, minimapa, céu e terreno): limpa, sem artefatos. Opção mantida
experimental e desligada por padrão.

### M09 — Shaders recusados no `glsl_input_att` (16/12)

Dumpeados os fragment shaders recusados no santuário (`dump_refused`, r32p1, `diag19`) e conferidos todos os logs M09
anteriores (mundo 100%, Ilha do Céu, Profundezas, santuário e 20 min):
- **Causa de >95% das recusas (40+ de 41 ocorrências):** `runtime/nvn/maxwell/translate.c` (linhas 1765 e 1826,
  `IADD.CC` e `ISCADD.CC`) emite `{ uint s = ...; uint t2 = ...; uint res = s + t2; cc = ...; }`. A variável local `t2`
  sombra o sampler `uniform sampler2D t2;` e faz `glsl_input_att.h` recusar qualquer shader cujo slot 2 leia um alvo
  de cor (`t2 is used other than as texture(t2, ...)`), como `fs_496ba070d616885c`, `fs_e80f5e77ca0ed38e` e
  `fs_df569fce8b4e3f2f` (todos fazem leitura de mesmo pixel no G-buffer, idêntica aos shaders aceitos).
- A única recusa legítima em todas as cenas medidas foi `fs 241d69a00` (`tsize0(` usado 8 vezes fora do helper).

**Correção (`uint t2` → `uint add_b` em `runtime/nvn/maxwell/translate.c`, `diag20`, 16/12):**
Retestado no Note (r32p1, `LARECOMP_FEEDBACK_INPUT_ATT=1;LARECOMP_AB=60:inatt;LARECOMP_BREAK_TRACE=1`, 200 s cada):
- **Recusas GLSL (`not readable as input attachments`):** **0** no mundo e **0** na Ilha do Céu (28 variantes no mundo,
  40 na Ilha).
- **Mundo (`seed-100pct-1102`, 4 pares alternados `b24..b31`):** `breaks/quadro` **10,00 → 0,00** (antes do fix: 9,6 → 3,3);
  fps **6,07 → 6,40 (+5,5%, 3/4 pares)**. Imagem limpa (`frame_01400.png`).
- **Ilha do Céu (`seed-sky-1102`, 5 pares alternados `b24..b33`):** `breaks/quadro` **10,39 → 0,00** em regime permanente
  (antes do fix: 9,3 → 2,9); fps **7,14 → 7,23 (+1,4%, 2/5 pares)**. Imagem limpa (`frame_01400.png`).

### Otimizações gerais pós-passagem (16/12)

- **G03 a frio (POCO, `diag17`, `LARECOMP_NSO_COLD=1`, 2+2 alternadas de 25 s):** mapeado (`main` 93,8 / 61,3 ms,
  `sdk` 14,6 / 11,8 ms, pico delta +93,5 / +82,7 MB) contra `whole` (`main` 92,4 / 81,3 ms, `sdk` 15,2 / 13,8 ms, pico
  delta +104,9 / +107,7 MB) — sem regressão de leitura a frio, com economia de ~11–25 MB no pico.
- **G07 — `stage_set_fast` (`LARECOMP_VK_FAST_SET`, ligado por padrão no Android; `=0` desliga, `diag19`):** em
  `runtime/nvn/vulkan/exec.c`, usa `DescriptorPlan` para calcular o hash do descriptor set inline sem montar o array de
  6 KB `VkWriteDescriptorSet[96]` no caminho de cache-hit (~88%), deixando a montagem dos writes num helper `noinline`
  (`stage_set_miss`).
  - **POCO (Turnip V37, mundo `seed-100pct-1102`, 60 fps forçado, `fastset60`, A/B `LARECOMP_AB=150:fastset`, 200 s):**
    - janelas `[vk]`: **56,46 → 57,60 fps (+2,0%)**;
    - 29 pares alternados `[pace]`: render **15,48 → 15,26 ms (−0,22 ms, −1,4%)**, lado 1 mais rápido em **22/29 pares**;
      período 17,61 → 17,43 ms (**56,80 → 57,39 fps**);
    - trecho abaixo do teto de 60 fps (blocos 24–57, 17 pares): render **17,18 → 16,89 ms (−0,29 ms, −1,7%)**, mais rápido
      em **14/17 pares**, **54,74 → 55,68 fps (+0,94 fps)**.
  - **Note (r32p1, `dump_refused`, 150 s):** `LARECOMP_VK_FAST_SET=1` + `LARECOMP_FEEDBACK_INPUT_ATT=1`, imagem limpa
    (`frame_01300.png`, Santuário Rasitakiwak).
- **RomFS overlay `fd` race (`runtime/services/fs.c`):** `romfs_read` passou a abrir `ov[i].fd` com leitura atômica +
  CAS (`__atomic_compare_exchange_n`), fechando o `fd` sobressalente em caso de corrida.
- **G07-B — `draw_` / `texture_info` fast path (descartado, 16/12, `diag21`):** testado no POCO (Turnip V37, mundo
  60 fps, `fastdraw60`, A/B `LARECOMP_AB=150:fastdraw` sobre `LARECOMP_VK_FAST_SET=1`, 200 s) com `Prog->fs_hash`, memo
  estendido em `texture_info` + sampler inline e cache de `vkey`/`fkey` por `vi_gen`/`rt_gen`:
  - 33 pares `[pace]`: render **15,82 → 15,73 ms (−0,09 ms, −0,6%, 19/33 pares)**;
  - trecho abaixo de 59 fps (20 pares): render **17,33 → 17,20 ms (−0,13 ms, −0,7%, 13/20 pares)**, **54,82 → 55,11 fps
    (+0,29 fps, 12/20)**.
  - Dentro do ruído: descartado e revertido.
- **G08 — Perfil visual leve no Note (r32p1, `diag21`, mundo `seed-100pct-1102`, 160 s cada, 16/12):**
  todos os hooks nativos confirmados no log (`[totk]`):
  - `g08_base` (padrão): **5,97 fps**, 3.261 draws/q, 196,9 passes/q;
  - `g08_c2` (`LARECOMP_SHADOW_CASCADES=2`): **5,72 fps (−4,2%)**, 3.764 draws/q (+503 draws/q), 195,3 passes/q;
  - `g08_s256` (`LARECOMP_SHADOW_RES=256`): **5,73 fps (−4,0%)**, 3.268 draws/q, 197,0 passes/q;
  - `g08_nofxaa` (`LARECOMP_GAME_FXAA=0`): **5,95 fps (−0,3%)**, 3.262 draws/q, 194,6 passes/q;
  - `g08_combo` (`CASCADES=2;RES=256;FXAA=0`): **6,24 fps (+4,5%)**, 3.783 draws/q, 193,3 passes/q (bordas de sombra
    visivelmente serrilhadas em `frame_01400.png`).
  - Nenhuma variante superou a variação entre execuções do Note (~7%); na Mali-G68 o gargalo continua nos passes de
    G-buffer 1600×896, não nas sombras ou no FXAA. Nenhum perfil novo adicionado ao menu ou aos padrões.

### Protocolo do M04 (Note, save de 100%)

- p1 (r32p1) e p2 (MaliSX2), 300 s cada:
  - roteiro: giro da câmera, mapa (MINUS), volta, inventário (PLUS), volta e a cortina de notificações aberta e fechada
    3 vezes aos 235 s;
  - mapa e menus desenhados certos nos dois drivers;
  - nenhuma recriação de swapchain e nenhum erro na cortina;
  - fps no mundo 5,99 (r32p1) e 8,14 (MaliSX2);
  - os picos de 700–980 ms a cada 100 quadros são as próprias capturas (`SCREENSHOT_EVERY=100`).
- L20 (r32p1, 1260 s, giro da câmera a cada 400 quadros):

| Trecho | fps | pior quadro |
|---|---|---|
| 2–4 min | 5,65 | 4750 ms (fim do carregamento) |
| 4–22 min, de 2 em 2 min | 6,23–6,80 | 184–217 ms |

  - A memória da GPU ficou parada em 2144 MB.
  - As texturas vivas ficaram em 1138–1198 MiB (médias de 4 min), sem crescer.
  - Nenhuma queda. A única parada foi a de 21 s no carregamento (compilador do r32p1, #141), que também apareceu na
    p1 (20 s).

## Recomendação (Mali em geral)

Pela tabela do TODO, lida para as Mali em geral e não só para o G68:

| Evidência | Resultado | Vale para |
|---|---|---|
| BC expandido domina a memória viva | Sim no driver da ARM: BC é 40% das texturas vivas no save de 100% e 50–54% na Ilha do Céu (expandidos: 186 e 212–260 MiB). Não no MaliSX2 (expandidos 15–16%) | Toda Mali no driver do sistema (`BC 0` em todos os logs vistos) |
| Espera dos shadows coincide com quadros lentos | Não: só na abertura, no save de 100% e na Ilha do Céu (parado, girando e andando) | Toda Mali (o jogo desenha nas texturas BC em qualquer driver) |
| Conversão na CPU domina a entrada em áreas novas | Não: andando na Ilha do Céu, 1,8 ms por quadro em média e pior janela de 6,4 ms por quadro, num quadro de ~150 ms | Cresce nas CPUs mais fracas (G52, G57), mas lá a GPU também é menor |
| Divisores acima de 1 reduzidos no aparelho | Não: nenhum pedido nesta cena | Depende do driver; a linha nova do log passa a dizer em cada aparelho |

0. **Antes de desempenho, a imagem: o binding do stream constante** (seção acima). Corrigido nesta branch e conferido
   no MaliSX2. Vale para todo driver que informe 16 bindings, e o LAS e o BOTW têm o mesmo código.
1. **M05 é o item que vale para todas as Mali.** Nenhum driver da ARM visto tem BC, então todas expandem BC4, BC5 e
   BC3 na CPU para formatos de 2 a 5,5 vezes o tamanho do jogo. Trocar por formatos comprimidos que toda Mali amostra
   (BC4 → EAC R11, BC5 → EAC RG11, BC3 → ASTC 4×4) economiza ~110 MiB no save de 100% e ~130–165 MiB na Ilha do
   Céu (cerca de 15% das texturas vivas), além do staging e da cópia de upload. O ganho pesa mais nas Mali com 4–6 GB,
   onde a memória derruba o jogo. No MaliSX2 o ganho cai para ~50 MiB (só BC4 e BC5). A condição para cada formato: a
   codificação na CPU não pode custar muito mais que a expansão de hoje (as tabelas do trace mostram isso por formato)
   e a imagem tem de ficar igual.
   **Medido no Note em 15/12 à noite** (seção "M05 no Note"):
   - imagem igual;
   - economia de 38 MiB no save de 100% e 125–150 MiB na Ilha do Céu no r32p1, e de 19 MiB no MaliSX2;
   - nenhum ganho de fps;
   - custo: travamentos de 75–103 ms por nível no ajuste das paletas EAC.

   Fica desligado e experimental. Para ligar nas Mali de 4–6 GB, falta:
   - cortar esses travamentos (paletas prontas ou ajuste mais rápido);
   - conferir se as texturas com a flag 0x4 recebem escrita da GPU, para soltar a regra que segura a maior parte do
     resto;
   - confirmar, com mais execuções alternadas, que as duas opções juntas não perdem fps.
   **Santuário, 15/12 à noite:** as paletas agora vêm prontas (aquecimento em thread com arquivo de cache) e os
   níveis lentos do EAC caíram de dezenas para dois por execução. No santuário, a economia foi de 69 MiB (−7%), sem
   mudar o fps nem a imagem. Nenhuma cópia da GPU para dentro de textura BC apareceu em 19 execuções. Falta ainda,
   para ligar por padrão nas Mali de 4–6 GB: mais execuções alternadas e o teste em outra Mali.
1a. **M09: os fins de pass do santuário são o maior custo achado nesta rodada.** São ~200–250 por quadro no Note,
   todos de dois shaders de decalque lendo o alvo de cor 3. Custam ~42% do quadro no r32p1 (4,1 → 7,1 fps quando
   desligados, de forma insegura). Cópias no lugar deles custam ainda mais (−32% / −70%). No mundo são ~14 por quadro
   e não pesam. **Atualização de 16/12:** a leitura do próprio pixel como input attachment, depois de uma barreira por
   região, é Vulkan 1.0 e funciona também no r32p1. Implementada como `LARECOMP_FEEDBACK_INPUT_ATT=1` (desligada):
   fins de pass 228 → 2 por quadro, **+76% no r32p1 e +37% no MaliSX2** no santuário, imagem igual. Os "6× mais
   draws" do Note eram a câmera apontando para outro lado, não a Mali. Próximos passos: medir no mundo, nas
   Profundezas e em outros santuários; testar numa Mali de outra geração; então decidir se vira padrão na Mali.
2. **M06 e M07 ficam adiados para todas as Mali.** Na Ilha do Céu, os BC shadows continuam só na abertura, e a
   conversão na CPU fica em ~1% do quadro (pior janela ~8%). Levar a conversão para a GPU (M07) poria trabalho numa
   GPU que já é o limite no G68 e nas Mali pequenas.
3. **Pedir logs a jogadores de outras Mali** (G57, G615, G720, G925, G1-Ultra) com `LARECOMP_TEXTURE_TRACE=1`
   depois da próxima versão. A linha `[vk-cap] instance divisor` já vem em qualquer log e diz, por driver, se a
   extensão existe e qual o limite. O M08 só entra se algum driver sem a extensão mostrar pedidos acima de 1.
4. **O MaliSX2 rende mais que o driver do sistema** (+26% na Ilha do Céu, 8,60 contra 6,80 fps, com ~40% menos memória
   de texturas) nas GPUs que ele suporta. Isso reforça a recomendação de usá-lo nesses aparelhos.
5. **Só no G68 e nas Mali pequenas:** o quadro é limitado pela GPU, e os dois grupos de G-buffer em 1600×896 levam
   25–31% dela. Nas Mali grandes (G720, G925, G1-Ultra) o que pesa é o modo de cópia, que não faz parte deste TODO.

A sobra de alocação do r32p1 em formatos nativos (R8G8 ×3,26, ~78 MiB a mais) é do mesmo tamanho que o ganho do M05
e precisa ser conferida em outro driver da ARM antes de virar trabalho.

## Limitações

- Cenas: o save de 100% (câmera parada e o protocolo do M04: mapa, menus, notificações, 20 min), a Ilha do Céu
  (parado, conversa com a câmera girando e ~15 s andando até cair da ilha) e um santuário (o save do usuário, parado
  com um giro de câmera). Ultrahand e partículas **não foram medidos**.
- Uma GPU só: as medições são todas do G68 MC4. O POCO X7 Pro (Mali-G720) citado no TODO não está entre os
  aparelhos de teste (o POCO do projeto é o F7 Ultra, Adreno). O que vale para as outras Mali vem dos logs dos
  jogadores (seção "Alcance") e ainda precisa de logs com o trace novo.
- Três repetições por variante só no MaliSX2 com o diagnóstico desligado. Os demais casos têm uma execução cada.
- CPU e GPU só aparecem nas execuções com VK_PROF e GPUPROF. As colunas "não medido" são as das execuções sem
  diagnóstico.
- A temperatura não foi controlada além da ordem alternada.
- O fallback exato do divisor (M08) não está feito: sem suporte, o divisor acima de 1 continua aproximado como 1, só
  que agora contado e registrado no log.

## Opções e como desligar

| Opção | Padrão | Efeito |
|---|---|---|
| `LARECOMP_TEXTURE_TRACE=1` | desligado | linhas antigas + tabelas novas de residência, CPU e shadows; desligado, não faz nada |
| `LARECOMP_VK_DIVISOR` (experimental, testes) | sem valor: KHR quando listada, senão EXT | `0`: nenhuma (como um driver sem suporte); `ext`: só a EXT, o comportamento de antes; `khr`: só a KHR |
| `LARECOMP_FEEDBACK_SNAP_LARGE=1` (#170) | ligado no Turnip; desligado nos demais (`=0` desliga) | draws grandes que gravam profundidade e leem o próprio alvo de cor leem uma cópia (até 8 por quadro); elimina blocos escuros no chão dos santuários no Turnip (−0,2% a 60 fps). Desde 22/12 (#218) o automático não copia enquanto os quadros têm 8 ou mais desses draws (mundo aberto): POCO, Turnip V37, 75%, campo aberto, `LARECOMP_AB=100:snapl`: 42,2 → 49,6 fps, ganho de 14 a 23% nos 14 pares; santuário segue com as cópias (9 por quadro) e sem blocos escuros em 4 de 4 capturas |
| `LARECOMP_VK_ZERO_BINDING=16` | sem valor: binding 16 se o driver tem mais de 16, senão o maior binding livre | `16`: binding 16 sempre, o comportamento de antes de 15/12 |
| `LARECOMP_BC_EAC=1` (experimental, M05) | desligado | BC4/BC5 como EAC R11/RG11 em vez de R8/RG8 |
| `LARECOMP_BC3_ASTC=1` (experimental, M05) | desligado | BC3 como ASTC 4×4 em vez de RGBA8 |
| `LARECOMP_BC_KEEP_FLAG4=1` (experimental, M05) | desligado | com `BC_EAC`/`BC3_ASTC`, mantém comprimidas também as texturas BC 2D com flag `0x4` do NVN (−211 MiB no pico na Ilha do Céu) |
| `LARECOMP_VK_DIVISOR_EXPAND=1` (experimental, M08) | desligado | streams com divisor acima de 1 sem extensão: expandidos por draw |
| `LARECOMP_BREAK_TRACE=1` (diagnóstico) | desligado | linha `[break]` a cada 2 s: os fins de pass por leitura no lugar, por shader de fragmento e alvo |
| `LARECOMP_FEEDBACK_INPUT_ATT=1` (experimental, M09) | desligado | render passes clássicos (Mali): um alvo de cor que o pass escreveu é lido como input attachment, sem terminar o pass |
| `LARECOMP_VK_FAST_SET=0` (G07) | ligado no Android (`=0` desliga) | caminho rápido em `stage_set`: hash inline via `DescriptorPlan`, adiando a montagem de `VkWriteDescriptorSet` só para cache-miss (−0,29 ms / +0,94 fps a 60 fps no POCO) |
| `LARECOMP_AB=<quadros>:fbnobreak` / `:dcopy` / `:fbbar` / `:inatt` / `:fastset` (testes) | — | alterna no meio da execução: ler no lugar sem terminar o pass (inseguro) / copiar a profundidade em vez de terminar o pass / barreira por região em vez de terminar o pass (leitura ainda indefinida; mede a barreira) / com `LARECOMP_FEEDBACK_INPUT_ATT=1`, o lado 0 termina o pass como sem a opção / alterna `stage_set_fast` |
| cache `files/cache/bc_eac_unorm.bin`, `bc_eac_snorm.bin` | gravados na primeira execução com `LARECOMP_BC_EAC=1` | paletas EAC prontas (versão e checksum; um arquivo ruim é recalculado) |

Mudanças de comportamento padrão:
- a KHR passa a ser usada nos drivers que só listam ela (`LARECOMP_VK_DIVISOR=ext` volta ao caminho anterior);
- o stream constante deixa o binding 16 nos drivers com 16 bindings (`LARECOMP_VK_ZERO_BINDING=16` volta ao caminho
  anterior);
- a tabela de updates de uniform para em 3/4 (sem interruptor: cheia, ela já copiava tudo);
- o stride de cópia passa a ser de cada command buffer (sem interruptor: é a regra do NVN);
- `LARECOMP_FEEDBACK_SNAP_LARGE` passa a vir ligado no Turnip (`LARECOMP_FEEDBACK_SNAP_LARGE=0` volta ao anterior);
- `stage_set_fast` passa a vir ligado no Android (`LARECOMP_VK_FAST_SET=0` volta ao anterior).

## Arquivos

- `runtime/nvn/vulkan/vk_divisor.h` (novo): decisão e mapeamento do divisor.
- `runtime/nvn/vulkan/texture_trace.h` (novo): contabilidade do trace (uploads, residência por alocação, shadows,
  tabelas).
- `runtime/nvn/vulkan/device.c`: consulta KHR/EXT, feature e propriedades; linha `[vk-cap] instance divisor`.
- `runtime/nvn/vulkan/dyn_vi.h`, `exec.c`, `vk.h`: mapeamento central, contadores e logs do divisor; chamada das
  tabelas do trace a cada linha `[vk]`.
- `runtime/nvn/vulkan/textures.c`: ganchos de criação, aposentadoria e liberação, uploads por nível e resoluções de
  shadow.
- `runtime/nvn/vulkan/vk_zero_binding.h` (novo): binding do stream constante dos atributos sem formato; `exec.c` o
  usa na chave do pipeline e na ligação dos streams.
- `runtime/nvn/vulkan/ubo_marks.h` (novo): a tabela de updates de uniform com a trava em 3/4; `exec.c` a usa.
- `runtime/nvn/nvn.h`, `runtime/nvn/cmdbuf.c`: strides de cópia por command buffer, gravados em cada cópia; `exec.c`
  os lê da cópia. `exec.c` também tem `LARECOMP_FEEDBACK_SNAP_LARGE` (`resolve_feedback`).
- `tools/test_vk_divisor.c`, `tools/test_texture_trace.c`, `tools/test_vk_zero_binding.c`, `tools/test_ubo_marks.c`
  (novos; incluídos em `tools/test_android_runtime.ps1`).
- `tools/mali_ref_runs.sh`, `tools/mali_ref_analyze.py` (novos): execuções e análise da referência.
- `runtime/nvn/bc_eac.c`, `bc_eac.h` (novos): BC4/BC5 → EAC; `runtime/nvn/bc3_astc.c`, `bc3_astc.h` (novos): BC3 →
  ASTC 4×4; `textures.c` escolhe o formato (`bc_keep_format`) e converte no envio (`bc_transcode`); o trace ganhou os
  tipos `bc-eac` e `bc3-astc`. `tests/test_bc_eac.c` e `tests/test_bc3_astc.c` (novos).
- `vk_divisor.h`: `vk_divisor_expand` e `vk_divisor_reach` (M08); `exec.c` os usa na ligação dos streams.
- `exec.c`: interruptores `fbnobreak` e `dcopy` do A/B (`resolve_feedback`), log `[break]` (`LARECOMP_BREAK_TRACE`) e log
  `[bcwrite]` (cópias da GPU para dentro de textura BC, a primeira de cada textura); `device.c`: linha
  `[vk-cap] target feedback`.
- `bc_eac.c`, `bc_eac.h`: aquecimento das paletas (com e sem sinal) numa thread em nice 10, com os arquivos
  `cache/bc_eac_unorm.bin` e `cache/bc_eac_snorm.bin`; `textures.c` o inicia quando o EAC é ligado.
- `runtime/nvn/vulkan/glsl_input_att.h` (novo): a reescrita do GLSL para input attachments; `tools/test_glsl_input_att.c`
  (novo) a testa.
- `exec.c`: variantes de programa (`get_program_fetch`), escolha em `resolve_feedback`, descritores
  `INPUT_ATTACHMENT` em `stage_set`, barreira por região antes do draw, interruptores `fbbar`, `inatt` e `fastset`
  (`stage_set_fast` / `LARECOMP_VK_FAST_SET=1`); `rpcompat.c`: `vk_feedback_input_att`, input attachments nos render
  passes do jogo (`vk_rp_compat_ex`, `vk_begin_rendering_ex`); `shaders.c`: `vk_reflect` reconhece `subpassInput`;
  `replay.h`/`replay.c`: barreira com flags de dependência (`rpMemBarrierFlags`); `runtime/nvn/maxwell/translate.c`:
  variável local `uint t2` renomeada para `uint add_b` em `IADD.CC`/`ISCADD.CC`; `runtime/services/fs.c`: abertura
  atômica (CAS) de `ov[i].fd` em `romfs_read`.

## Comandos

```sh
# APK
cd android/totkrecompandroid && ./gradlew assembleDebug
# testes de CPU no PC (WSL)
gcc -std=gnu11 -O1 -fsanitize=address,undefined -Wall -Wextra tools/test_vk_divisor.c -o /tmp/dv && /tmp/dv
gcc -std=gnu11 -O1 -fsanitize=address,undefined -Wall -Wextra tools/test_texture_trace.c -o /tmp/tt && /tmp/tt
gcc -std=gnu11 -O1 -fsanitize=address,undefined -Wall -Wextra tools/test_vk_zero_binding.c -o /tmp/zb && /tmp/zb
gcc -std=gnu11 -O1 -fsanitize=address,undefined -Wall -Wextra tools/test_ubo_marks.c -o /tmp/um && /tmp/um
gcc -O2 -Wall -Wextra -Iruntime/nvn -Iruntime/nvn/vulkan tools/test_glsl_input_att.c -o /tmp/gia && /tmp/gia
gcc -O2 -Wall -Wextra -Iruntime/nvn tests/test_bc_eac.c runtime/nvn/bc_eac.c -lm -lpthread -o /tmp/eac && cd /tmp && ./eac
gcc -O2 -Wall -Wextra -Iruntime/nvn tests/test_bc3_astc.c runtime/nvn/bc3_astc.c runtime/nvn/bc1_astc.c runtime/nvn/astc.c -lpthread -lm -o /tmp/b3 && /tmp/b3
# no celular: NDK clang --target=aarch64-linux-android30 (como em tools/test_android_runtime.ps1), adb push e execução
# referência: lista de execuções (nome, APK, driver, segundos, variáveis) e análise
ANDROID_SERIAL=<serial> SETTINGS=<ini de teste> tools/mali_ref_runs.sh runs.txt out/
# Ilha do Céu andando: SEED=seed-sky-1102 MOVE=1600:B:6,1640:B:6,1680:B:6,1720:B:6,1760:B:6,1800:B:6,1850:STICK_60:400,2270:RSTICK_RIGHT:90,2380:STICK_UP:400
py tools/mali_ref_analyze.py out/b1 out/i1 ...
```
