# Câmera do layout de ação (toque): pesquisa, causa e câmera direta (2026-11-30)

Pedido do usuário: a câmera do layout de ação está injogável pela sensibilidade; olhar como os ports de PC resolveram.

## Pesquisa

Tudo lido no GitHub em 2026-11-30 (nada baixado).

| Fonte | Licença | O que faz com a câmera | Serve para a 1.4.3? |
|---|---|---|---|
| [valentderah/totk-pc-recomp](https://github.com/valentderah/totk-pc-recomp) `runtime/mouse_direct.c` (889da4e) | MIT | Soma graus direto na câmera, depois de toda a curva do analógico: câmera livre, mira, luneta, poderes, Ultrahand, Recall, cavalo, escalada, trava de alvo, conversas, escudo-surfe. 0,08° por contagem | **Sim.** Os 73 pontos da 1.4.3 conferem, palavra por palavra, com o nosso `main` (277178b7dba1b6d4) |
| [Savage Wind](https://github.com/Revivedx/SavageWindRecomp) `runtime/hle/input.c`, `docs/controls.md` | MIT (Revivedx e Peiikai; o GitHub mostra "NOASSERTION") | BOTW 1.9.0. A versão atual não usa mais o analógico: responde à leitura de câmera do próprio jogo com graus (0,022° por contagem), sem aceleração nem teto; o mapa ainda usa o analógico. O clone local (575ad88) é da época do analógico emulado | Não: endereços do BOTW. Confirma a ideia |
| [Weeping of the Empire](https://github.com/daniel-madrid-07/weeping-of-the-empire) `engine/runtime/pc_mouse.cpp` | MIT | TOTK 1.0.0 no Windows; as taxas de giro (70 / 51 graus por segundo) que o totk-pc-recomp usa. Só vi a árvore do repositório, não li esse arquivo | Não (1.0.0) |
| [MacNativeGames](https://github.com/ly05010419/MacNativeGames) | MIT | Tem mouse look para outros jogos; o TOTK não tem câmera direta (busca por nome de arquivo e por "camera") | - |
| [totk-android](https://github.com/AurelioB/totk-android) | MIT | Toque por analógico (`touch_pad.m`); nada de ângulo direto na busca | - |
| Mods de emulador (Eden, yuzu, Ryujinx; UltraCam, NX Optimizer, coleção HolographicWings) | várias | Só por resumo de busca, não abertos: câmera livre e velocidade, nenhum mouse direto encontrado | Não encontrado |

O caminho do totk-pc-recomp é instrutivo: duas tentativas de inverter a curva do analógico
([valentderah/totk-pc-recomp#61](https://github.com/valentderah/totk-pc-recomp/issues/61) e
[#205](https://github.com/valentderah/totk-pc-recomp/issues/205)) foram fechadas sem merge; o que ficou foi o ângulo direto
([#558](https://github.com/valentderah/totk-pc-recomp/issues/558), [#753](https://github.com/valentderah/totk-pc-recomp/pull/753),
[#878](https://github.com/valentderah/totk-pc-recomp/pull/878), [#1301](https://github.com/valentderah/totk-pc-recomp/pull/1301)).

## Causa, no código do jogo

Entre o dedo e a câmera o arrasto antigo passava por sete etapas:

1. `drag_frame` (nosso): pixels do quadro viram velocidade, com média de 50% com o quadro anterior, e só uma vez por quadro
   apresentado; 15% de compensação de zona morta que o jogo não precisa (a dele é 0,5%).
2. Teto: 80% da altura da tela por segundo já é o analógico inteiro. Um movimento rápido de celular passa de 3 alturas por
   segundo, e o excesso é perdido.
3. `main+0x874c1c`: zona morta radial de 0,005 a 0,995 e corte no círculo.
4. `main+0x18e940`: o analógico vira velocidade por uma potência (`powf`).
5. `main+0x18ed0c`: dois filtros passa-baixa em cascata na velocidade vertical (`+0x118`, `+0x11c`).
6. A sensibilidade do jogo (`PlayerCamera +0xc9c`, 5 níveis) multiplica o resultado.
7. No quadro, velocidade x tempo: com o dedo parado o analógico ainda está inclinado até o quadro seguinte.

## Solução

`runtime/hle/cam_direct.c`, adaptado do totk-pc-recomp (MIT, crédito no `NOTICE.md`): o arrasto vira graus e entra na câmera
depois da curva do analógico, em 73 pontos do código (câmera livre, mira, luneta, poderes, Recall, cavalo, escalada, trava de
alvo, conversa, escudo, veículo e objeto segurado pela Ultramão). Cada palavra é conferida antes de trocada. Sem arrasto os
pontos devolvem o valor do jogo, então controle e giroscópio não mudam. Fora das câmeras cobertas, com a entrada bloqueada
(cena, menu) ou com uma lista do jogo aberta, o arrasto volta a ser analógico, como antes.

- A 100%, uma altura de tela gira 160 graus na horizontal; a vertical usa 75% disso, a mira (arco, arremesso) metade.
- Ajustes > Controles: "Direct camera" (ligado), "Camera sensitivity", "Vertical camera sensitivity", "Aim sensitivity (bow,
  throw)", traduzidos. O arrasto do layout clássico usa a mesma câmera.
- `LARECOMP_TOUCH_DIRECT=0` volta ao analógico; `LARECOMP_CAM_LOG=1` registra cada passo da câmera.
- A Ultramão usa o dobro do valor do port de PC (`HAND_PER_DEG` 0,25): com o original o objeto girava só 9 graus em 300 px.

## Medições

POCO F7 Ultra (3200 x 1440), APK debug versionCode 13, arrastos de `adb input swipe`, saves copiados, 30/11 18:22-18:53.
Antiga = `LARECOMP_TOUCH_DIRECT=0` no mesmo APK. Duas a três repetições por arrasto; o desvio da câmera nova ficou em 0,00 a
0,03 grau/100 px (salvo o arco). "Atraso" é o tempo entre metade do arrasto e metade do giro.

| Câmera livre, parado | Antiga 30 | Nova 30 | Antiga 60 | Nova 60 |
|---|---|---|---|---|
| 600 px em 1500 ms, graus/100 px | 4,1 | 11,2 | 4,2 | 11,2 |
| 600 px em 500 ms | 5,9 | 11,1 | 6,5 | 11,1 |
| 600 px em 150 ms | 1,5 | 11,1 | 1,7 | 11,1 |
| 60 px em 500 ms | 3,6 | 11,1 | 3,7 | 11,1 |
| 60 px em 80 ms | 1,2 | 11,1 | 3,1 | 11,1 |
| vertical, 250 px em 500 ms | 0,7 | 8,3 | 0,9 | 8,3 |
| atraso do giro horizontal, ms | 98 a 121 | 77 a 96 | 46 a 79 | 31 a 48 |
| primeira resposta vertical, ms | 155 | 76 | 88 | 40 |

A causa está nos números: a mesma distância gira quatro vezes menos quando o arrasto é rápido (o teto do analógico corta),
e a vertical gira de 7 a 8 vezes menos que a horizontal (os dois filtros do jogo).

| Outras situações | Antiga | Nova |
|---|---|---|
| Mira do arco, 400 px em 1500 ms, 30 fps (antiga) e 60 fps (nova), graus/100 px | 13,0 | 5,3 a 5,8 |
| Mira do arco, 400 px em 200 ms | 1,7 | 5,2 |
| Mira do arco, atraso em 1500 ms | 400 ms | 44 a 80 ms |
| Mira do arco, vertical (200 px em 1000 ms) | 4,6 | 3,7 |
| Correndo e em queda (60 fps), 600 px em 500 e 150 ms | não medido | 11,1 |
| Ascensão e mira da Ultramão sem objeto | 3,4 e 1,9 (lento e rápido) | 11,1 |
| Ultramão segurando um avião da Autoconstrução, 300 px em 500 e 120 ms | não medido | 5,1 e 4,5 |

Conferido também: lista de armas com o dedo no ícone (o arrasto muda a seleção, câmera parada), inventário (a câmera não se
mexe), roda de poderes, Autoconstrução (cai no analógico, como previsto) e o gesto de sacudir a Ultramão: em duas tentativas
o avião se soltou; o avião (feito de zonaíte) sumiu ao se soltar, o que parece regra do jogo, mas não comparei com o analógico.

## Não testado

- Sensação no dedo: as medidas são de arrastos injetados, e quem decide se ficou bom é quem joga.
- Cena, trava de alvo, veículo, cavalo, luneta, câmera da Purah Pad, Recall, escudo-surfe, arremesso, dirigir planador.
- Dois dedos ao mesmo tempo (andar e girar): o `adb input` só manda um; a corrida foi por botão injetado no analógico.
- Objeto segurado com a câmera antiga, outros aparelhos, outras taxas de atualização da tela.
- Sensibilidade padrão (160 graus por altura) é palpite calibrado só pelos números.
