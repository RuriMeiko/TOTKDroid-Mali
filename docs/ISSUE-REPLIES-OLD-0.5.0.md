# Respostas às issues antigas (postadas em 27/11; fechadas #24 #53 #25 #48 #52 #6 #39)

34 issues abertas em que a última palavra não era nossa (#3 a #74).

**Fechar como resolvidas** (a pessoa confirmou, ou a correção está numa versão publicada):

- #24 e #53: a queda depois do menu, confirmada corrigida na 0.3.4.
- #25: arquivos faltando na extração; a própria pessoa resolveu.
- #48: as leituras no lugar no Adreno 740; confirmado.
- #52: o Subterrâneo no A840; corrigido na 0.3.0, a pessoa agradeceu.
- #6: o romfs sem Version.txt, corrigido na 0.2.2 (016ef2a4).
- #39: não fecha mais na 0.3.1. O fps baixo continua no #61.

**Pedidos de recurso** (#3 e #12, rodar direto do NSP): respondidos e deixados abertos.

---

## #74 - inglês

TOTKDroid doesn't provide game files, and links to them can't be shared here. You need your own copy of *Tears of the Kingdom* with update 1.4.3, dumped from your Switch (for example with nxdumptool), as `exefs` and `romfs` (or the `romfs` as a single `romfs.bin`).

## #73 - inglês

Thanks for the report! Your shrine drop was the same as #65: each frame copied a draw target thousands of times. 0.4.0 turned *Draw-target reads in place* on under Automatic for Mali, and **0.5.0-beta** adds more Mali changes. Could you check the first shrine on 0.5.0 (with no Driver variables) and say whether looking inside still drops it to single digits? A log from there would help.

## #72 - inglês

Thanks! The screenshots don't show where it closes. Please turn on **Save a log file** and, after a force close, open the game once more and attach `totkrecomp-log-previous.txt` (the log of the run that closed). On the Exynos 2400, another player (#51) reports that only Samsung's own driver and Mdiex work right now, not RADV, so please try **0.5.0-beta** with the system driver too.

## #70 - português

Obrigado pelo relato detalhado! Respondendo às perguntas:

1. **Artefatos:** o `storage16 0` não deve ser a causa, porque o tradutor tem caminho para GPUs sem ele. Os quadrados e as manchas coloridas no modo de cópias foram atacados em várias versões depois da 0.3.4. Na 0.5.0, as texturas que o jogo preenche na CPU são checadas a cada quadro, e há a opção *Vídeo > Esperar pelos shaders* para o que pisca enquanto um shader é montado. Não tenho um driver específico para recomendar no 618.
2. **Custo:** o *Vídeo* já tem Qualidade das sombras, Sombras (desligar todas), Distância de desenho, Anti-aliasing do jogo e a Resolução de saída. Na 0.5.0, com saída abaixo de 900 linhas e 1x, a cena é desenhada nesse tamanho, o que alivia a GPU. Uma aba de desempenho mais agressiva para celulares de entrada está anotada.
3. **O crash com ~4,8 GB:** é bem provável que seja memória num aparelho de 8 GB. Teste com *Vídeo > Economia de RAM: Ligado*.

Pode testar a **0.5.0-beta** e mandar um log? O 618 é um Adreno 6xx, então a memória do jogo continua no modo de cópias.

## #69 - inglês

Thanks for the report. That log is from an early version, and a lot changed since then for the Dimensity 8400. Could you try **0.5.0-beta** and see whether using Recall still crashes? If it does, open the game again right after and attach `totkrecomp-log-previous.txt`. The missing shield pictures in the inventory are tracked in #67.

## #67 - inglês

Thanks, confirmed: some fused weapon icons come out wrong or black. The game draws those icons itself when a weapon is fused, and that draw doesn't come out right yet. It's still open, and #76 and #69 have reported it too.

## #65 - inglês

Thanks for testing it, and @Chestienut too. With in-place reads the shrine went from 6-7 to 12-13 fps and nothing looked wrong, so **0.4.0 turned them on under Automatic for Mali**. You no longer need `LARECOMP_FEEDBACK_INPLACE=1`. **0.5.0-beta** adds more Mali changes. Could you check the Shiren area on 0.5.0 with no Driver variables and attach a log?

## #64 - español

Gracias por el log. En la Mali-G925 la memoria del juego va por copias: el driver no permite colocarla donde el juego la espera. Eso explica los 8-20 fps.

La **0.5.0-beta** corrige el modo experimental que la pone en bloques compartidos con la GPU, que en otra G925 fallaba al empezar (#94). ¿Puedes probarla con esto en *Variables del driver* (separadas por un espacio)?

`LARECOMP_VK_MEMFD=1 LARECOMP_VK_MEMFD_AHB=3`

Activa *Guardar un archivo de log*, juega un minuto en el mundo abierto y adjunta `totkrecomp-log.txt`. Si el juego se cierra o se ve mal, borra las variables.

## #62 - inglês

Thanks, confirmed: the touch controls stay on the classic layout. It's still open and on my list. For the random slowdowns, 0.4.0 and 0.5.0 have fewer shader stalls, so please give **0.5.0-beta** a try.

## #61 - español

Gracias por los logs. En el Xclipse 530 la memoria por archivo compartido hace cerrar el juego, así que déjala apagada. Desde la 0.3.2 cambiaron bastantes cosas en el modo de copias que usa tu GPU: los vértices se guardan entre cuadros, hay menos copias por cuadro y menos pausas al compilar shaders.

¿Puedes probar la **0.5.0-beta** con *Resolución de salida* en 720p y adjuntar un log de unos minutos en el mundo abierto? (Cierro el #39, que era el cierre al pulsar Jugar, y seguimos aquí con el rendimiento.)

## #57 - português

Obrigado pelos testes! Os quadrados magenta da Economia de RAM foram corrigidos na 0.3.2. Desde então a Mali também ganhou:

- leituras do alvo no lugar no modo Automático;
- menos cópias de vértices;
- a 0.5.0, com mais mudanças do ramo Mali do Savage Wind.

Pode testar a **0.5.0-beta** com a Economia de RAM ligada e dizer se os quadrados sumiram e como fica o fps? Um log ajuda.

## #54 - inglês

**0.5.0-beta** turns *Game memory on the GPU* on under Automatic for Adreno 7xx, your 732 included (#84). On an Adreno 750 that took the Sky Islands from ~15 to 27-30 fps at 720p, since the game memory no longer goes through CPU copies. It stays off below ~7 GB of RAM. Could you try it and attach a log?

About the tablet and the unlocked aspect ratio: 0.5.0 also moves the HUD to the screen's edges with Unlocked. If the image still doesn't fill a wide screen, please send a screenshot with the setting on.

## #53 - inglês

Fixed in 0.3.4 and confirmed, thanks! Closing.

## #51 - inglês

Thanks for testing! For the two things left on 0.3.4:

1. **Link's shadow flickering:** 0.5.0-beta has the option *Video > Wait for shaders*. A draw then waits for its shader instead of being skipped. On my phone, the flickering scenery, grass and shadows stopped with it on. Could you see whether Link's shadow steadies with it?
2. **The stretched polygons:** 0.5.0 checks textures the game fills on the CPU every frame, not every 8th. That cut the scenery coming and going here. Please say whether the stretching still flashes.

A log from 0.5.0 with *Wait for shaders* on would help.

## #50 - inglês

Thanks for the logs. Your second one shows the CPU as the limit (80-100%, GPU at 30%), and on 6 GB the game memory stays on CPU copies, since there isn't enough RAM to place it on the GPU. Since then the render thread got lighter: fewer shader stalls (0.4.0), and the vertex copies on the Sky Island cut by about 10x. Could you try **0.5.0-beta** with RAM saving on and say where it stays? A log helps.

## #49 - chinês e inglês

感谢反馈！截图看不出崩溃的原因。请打开 **Save a log file（保存日志文件）**，崩溃后重新打开一次游戏，然后附上 `totkrecomp-log-previous.txt`（崩溃那一次的日志），并试试刚发布的 **0.5.0-beta**。

Thanks! The screenshot doesn't show why it crashed. Please turn on **Save a log file**, open the game once more after the crash, attach `totkrecomp-log-previous.txt` (the log of the run that crashed), and try **0.5.0-beta**.

## #48 - inglês

Great, thanks for confirming! Closing.

## #45 - português

Obrigado pelos logs! Desde a 0.3.1 a Mali ganhou várias coisas:

- **0.4.0:** leituras do alvo no lugar no Automático. Nos santuários, uma Mali copiava o alvo ~4.000 vezes por quadro.
- **0.4.0:** menos cópias no modo de cópias.
- **0.5.0:** alvos inteiros estreitos, barreiras só de fragmento e alvos não desenhados fora do passe.

Pode testar a **0.5.0-beta**, sem variáveis, no mesmo trecho e mandar o log? Diz também se os glitches ainda aparecem.

## #42 - chinês e inglês

感谢日志！POCO F7 Pro（Adreno 750）在刚发布的 **0.5.0-beta** 里，"Game memory on the GPU" 的自动模式已为 Adreno 7xx 打开（#84），游戏内存不再通过 CPU 复制。请试一下，如果还会闪退，重新打开一次游戏并附上 `totkrecomp-log-previous.txt`。

Thanks for the log! On the POCO F7 Pro (Adreno 750), **0.5.0-beta** turns *Game memory on the GPU* on under Automatic for Adreno 7xx (#84), so the game memory no longer goes through CPU copies. Please try it, and if it still crashes, open the game once more and attach `totkrecomp-log-previous.txt`.

## #39 - inglês

Thanks for confirming the crash is gone since 0.3.1. Closing this one; the low frame rate on the Xclipse 530 continues in #61.

## #36 - inglês

The first start builds the game's shaders, which is most of the wait. Since 0.4.0 each shader's translation is cached (`.smeta`), so from the second start on it's much quicker. On 0.5.0-beta, does it still take very long, and does it happen on every start or only the first? A log would show where the time goes.

## #34 - português

Obrigado pelos testes! Desde a 0.3.2 a Mali ganhou leituras do alvo no lugar no Automático (0.4.0) e mais mudanças na 0.5.0. Na G615, a memória do jogo ainda vai pelo modo de cópias, porque o driver não deixa colocá-la onde o jogo espera.

Pode testar a **0.5.0-beta** e mandar um log? Se o GitHub não aceitar o arquivo, um link do Google Drive serve.

## #31 - inglês

Since that report, several things changed on Adreno 735:

- the vertex cache keeps only what the last frames drew;
- *Video > RAM saving* (On) uses smaller textures;
- on 0.5.0-beta, Automatic places the game memory on the GPU for Adreno 7xx (#84), which cuts the copies.

Could you try 0.5.0 and say whether the drop to 10-15 fps still comes with time? A log from when it drops helps.

## #28 - inglês

Thanks! The touch buttons changed a lot since then (the Zonai icons, the abilities' buttons). Could you try **0.5.0-beta** and say whether L and ZL on the touch screen work now?

## #27 - inglês

Thanks for testing every version! The shrines at 2-3 fps were the same as #73 and #65: each frame copied a draw target thousands of times. **0.4.0 turned in-place reads on under Automatic for Mali**, and 0.5.0-beta adds more Mali changes. Could you check a shrine on 0.5.0 and attach a log?

## #25 - inglês e chinês

Glad you found it: files missing from an incomplete extraction. Closing.

很高兴找到了原因：解压不完整导致部分文件缺失。关闭此问题。

## #24 - inglês

Confirmed fixed in 0.3.4, thanks! Closing (same as #53).

## #23 - inglês

Since 0.2.2 there's **Settings > Controls > Motion sensor**. Set it to **Phone** and the phone's gyroscope is used even with the controller attached. Some controllers report a gyroscope they don't have, and their noise muted the phone's. Could you try it on **0.5.0-beta** and say whether motion aiming works with the GameSir X5 Lite?

## #18 - inglês

Thanks! Google Drive links need a sign-in to open, so I couldn't read the log. Could you try **0.5.0-beta** and, if it still crashes, attach `totkrecomp-log-previous.txt` here directly (drag the file into the comment box)?

## #14 - español

¡Gracias! Desde entonces hay menos tirones:

- **0.4.0:** el resultado de traducir cada shader queda guardado, y un dibujo que espera su shader pasa delante de la fila.
- **0.5.0-beta:** la opción *Video > Esperar a los shaders* quita lo que parpadea mientras se crea un shader, a cambio de una pausa corta.
- **0.5.0-beta:** la memoria del juego va a la GPU en el Adreno 750 en modo Automático.

¿Puedes probar la 0.5.0 y contar cómo va?

## #12 - español

TOTKDroid no lee el NSP directamente: para descifrarlo hacen falta las claves de tu consola, y el proyecto se mantiene fuera de las claves a propósito. Lo que sí sirve:

- el `romfs` como **un solo archivo `romfs.bin`**, en lugar de sus ~300.000 archivos;
- la opción de usar los archivos en su lugar, sin copiarlos.

Lo dejo abierto como pedido.

## #6 - inglês

This was the romfs having no `Version.txt` (as the comment above found): 0.2.2 no longer needs it, and since 0.3.0 the "no game files" message says what it found in each folder searched. Closing; if it still happens on **0.5.0-beta**, please reopen with a screenshot of the message.

## #3 - português

Obrigado pelos votos! Rodar direto do NSP exigiria as chaves do console para descriptografar, e o projeto fica fora disso de propósito. Então, por enquanto, o caminho continua sendo `exefs` com `romfs` ou com `romfs.bin`. Deixo aberto como pedido.

O TOTK não tem DLC, e por isso não há AOC para o app ler.
