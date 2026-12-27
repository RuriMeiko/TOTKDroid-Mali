# S2NFG e S2NSR no TOTKDroid (experimental, desligados por padrão)

- **S2NFG** (Swap2 Neural Frame Generation): gera um quadro entre dois do jogo. A GPU alinha os quadros pela câmera e pela
  profundidade; uma rede INT8 na NPU corrige o alinhamento. Vídeo > Geração de quadros > motor.
- **S2NSR** (Swap2 Neural Super Resolution): amplia a cena; Bicubic na GPU mais o resíduo de uma rede INT8 na NPU. Vídeo > Upscaler.
- Só em Snapdragon com Hexagon v73, v75, v79 ou v81, e só em APK compilado com o QNN SDK da Qualcomm
  (`-PtotkQnn=<pasta do SDK>`). A licença do SDK vai junto nos assets do APK. Ela permite distribuir as
  bibliotecas em código objeto dentro de um aplicativo (seção 1, iv), não separadas dele; veja o `NOTICE.md`.
- Os pesos não estão no repositório (vêm da imagem do jogo). `-PtotkNpuWeights=<pasta>` (ou a variável `TOTK_NPU_WEIGHTS`), junto
  com `-PtotkQnn`, põe no APK os que estiverem na pasta: `s2nsr.ndsw`, `s2nfg.nfgw` ou os dois.
  Na versão pública, só o `s2nsr.ndsw`: o S2NFG não ganhou nada visível com a rede (veja os resultados).
- O arquivo do jogador, `<arquivos do app>/npu/s2nsr.ndsw` ou `npu/s2nfg.nfgw`, vale mais que o do APK. Sem nenhum dos dois, o S2NFG
  usa só o alinhamento e o S2NSR um realce simples.
- Com pesos, o S2NFG alinha em 640x360, o tamanho em que a rede foi treinada. Sem eles, acompanha a resolução interna, até 1280x544, com
  falhas menores nos contornos (veja os resultados). Para testar sem os pesos do APK: `LARECOMP_S2NFG_WEIGHTS=` (vazio) na linha de lançamento.

## Refazer o treino

1. Dados (APK de teste depurável, uma cópia de save por lugar; ~75 s por lugar):
   `SETTINGS=s2test.ini DRIVER=<Turnip> tools/s2_capture.sh <dados> <save>...`
2. S2NSR: `tools/s2nsr_train.py <dados>/pairs s2nsr.ndsw --gap 99999 --hold 03,06,11 --test 02,07,13 --report r.json --vector v.vec`
3. S2NFG: `tools/s2nfg_train.py <dados>/frames s2nfg.nfgw --hold 02,11,13 --cache amostras.pt --report r.json --vector v.vec`
   (os lugares 07 e 08 ficaram de fora: as rajadas pegaram tela de carregamento)
4. Paridade NPU x treino: `tools/npu_parity.sh sr|fg <pesos> <v.vec> [serial]`. Tolerância: média até 0,5/255, máximo até 2/255.

Precisa de Python com torch, numpy e pillow.

## Resultados (22/12/2026, POCO F7 Ultra, 16 lugares: 1.920 quadros e 155 pares)

Tudo em 1/255, em lugares inteiros nunca usados no treino.

| S2NSR (30 pares) | erro médio | PSNR | erro nas bordas | nitidez (1 = original) |
|---|---|---|---|---|
| Bicubic | 1,361 | 41,83 dB | 1,088 | 0,602 |
| FSR 1 | 1,432 | 41,38 dB | 1,231 | 0,755 |
| rede, 8 bits | 1,389 | 41,56 dB | 1,141 | 0,743 |

A verdade é a cena desenhada em 2x a saída e reduzida, sem a diferença de iluminação em escala maior que ~16 px, que muda com
a resolução. Contra a imagem crua os três empatam (30,51, 30,45 e 30,38 dB). A rede erra menos que o FSR 1 com nitidez
parecida, mas não menos que o Bicubic; uma rede ~13 vezes maior também não passou dele. O ganho visível é pequeno.

| S2NFG (135 amostras) | erro médio | PSNR | erro no que se move |
|---|---|---|---|
| repetir o último quadro | 6,072 | 27,62 dB | 19,865 |
| misturar os dois quadros | 5,047 | 29,36 dB | 16,319 |
| só o alinhamento | 2,822 | 31,62 dB | 19,038 |
| alinhamento + rede, 8 bits | 2,810 | 31,85 dB | 18,821 |

Com a câmera prevista, como no celular: 3,010 sem a rede e 2,992 com ela. Quase todo o ganho vem do alinhamento.

- **Paridade**: S2NSR média 0,017, máximo 1/255; S2NFG média 0,016, máximo 1/255. O primeiro S2NFG reprovou (máximo 6): a rede
  amplificava o arredondamento. Resolvido no treino (`--steady`).
- **Pontos pretos** (achado do BOTW): o bicúbico passava para baixo dos vizinhos ao lado de bordas fortes. Nos pares eram raros (13 pixels
  em 45 pares, 0 nos outros 110). A saída agora fica a no máximo 10% além dos 4 texels vizinhos: 0 pontos nos pares, erro igual ou um
  pouco menor. No POCO, em Profundezas (raiz de luz), o mesmo quadro do jogo composto com o shader antigo e com o novo:

  | cena -> saída | quadros | com pontos, antes | pontos, antes (máximo num quadro) | pontos, depois |
  |---|---|---|---|---|
  | 640x358 -> 1920x1080 | 40 | 11 | 429 (56) | 0 |
  | 1280x717 -> 1920x1080 | 24 | 0 | 0 | 0 |

  São traços pretos de 1 pixel ao lado da luz da raiz; fora deles a imagem quase não muda (0,02 a 0,03/255 em média). Em 1280x717 o defeito não
  apareceu nesse trajeto, então ali só se vê que a correção não estraga nada.
- **Custo do S2NSR** (campo, lugar 03, meta de 60 fps, cena em 1280x717, NPU em `nom`, com a correção; rodadas alternadas de ~14 janelas):

  | rodada | FSR 1 | S2NSR |
  |---|---|---|
  | 1 | 59,8 fps (mínimo 57,0) | 58,0 fps (mínimo 54,0) |
  | 2 | 59,4 fps (mínimo 57,0) | 57,1 fps (mínimo 55,1) |

  Cerca de 2 fps a menos, com a NPU em 3,0 ms por quadro. O celular estava mais frio (bateria a 32 a 36 °C) que na primeira medida, sem a
  correção (a 40 °C: 55 e 56 fps contra 58 a 60 do FSR 1; em `burst`, 45 a 56): compare só dentro da mesma sequência. A CPU é mais
  limitada com o S2NSR, então uma sessão longa pode custar mais.
- **Custo do S2NFG**: 30 para 60 fps, NPU em 1,6 ms por quadro gerado.
- **Os dois juntos**, mesmo lugar, meta de 30: 30 para 60 fps, estáveis, 1.164 quadros gerados, sem erro no log; NPU em 3,1 ms (S2NSR) e 2,0 ms
  (S2NFG) por quadro. Uma rodada de 1 minuto; imagem vista em uma captura, sem defeito aparente.
- **S2NFG com e sem pesos** (22/12, pesos dentro do APK, um lugar no campo, Link correndo e a câmera girando, cena em 1280x717, meta de 30, S2NSR
  ligado nas duas): 30 para 60 fps nas duas. Com pesos (640x360), 1,7 ms de NPU mais 2,7 ms de espera pela GPU por quadro gerado; sem pesos
  (976x544), nenhum dos dois. Nos quadros gerados, as falhas onde a grama passa na frente da casa aparecem nas duas formas, em blocos maiores com
  os pesos. Sem ganho visível da rede. Uma rodada de cada; não há o quadro verdadeiro para medir o erro.
- **Limites vistos**: ao girar a câmera, a faixa nova na borda repete o último quadro; contornos do que se move sozinho ficam irregulares.

## Não testado

Outros aparelhos (só o Hexagon v79 do POCO), sessões longas, consumo e temperatura medidos à parte, o modo de interpolação
(`LARECOMP_S2NFG_MODE=1`), e a avaliação visual de um jogador.
