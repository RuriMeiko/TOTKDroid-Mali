# Respostas depois da 0.5.0 (postadas em 27/11; #83 fechada)

O que os logs mostram:

- **#96** (vivo X300, Mali-G1-Ultra r54p1, 0.4.0, sem variáveis): heap no modo de cópia, 1,1-1,7 GB de upload a cada 2 s, 9-10 fps. O driver oferece host import.
- **#95** (Pixel 9 Pro, Mali-G715 r54p3): é um build do main depois da a3a9130b, porque o log já tem "color targets left out". Mesmo com o RT_NARROW, o texto continua invisível. O heap em blocos AHB falha na checagem de coerência (a GPU não vê os bytes da CPU), então a 0.5.0 também cai no modo de cópia. O driver oferece host import.
- **#94** (Xiaomi 2602BRT18C, Mali-G925 r49p1):
  - O heap em blocos falhou com errno 13, o mesmo do X7 Pro, que a 0.5.0 corrige (6ca01810).
  - 20-27 fps na Ilha, 11-15 fps no santuário.
  - SIGSEGV no código do jogo em `0x3000000090` aos 26 minutos (guest pc main+2b8464), provavelmente o crash com a Ultrahand.
- **#93 / #90** (EggNoRanTea, Dimensity 8400, Mali-G720 r49p1):
  - No #90 as variáveis foram escritas com vírgula (`,LARECOMP_VK_MEMFD_AHB=3`), então o heap em blocos nem começou.
  - No #93 começou e falhou com errno 13, o mesmo caso.
  - As execuções anteriores terminaram com "SwipeUpClean" e pss de 6-7 GB, sem crash no log.
  - O log tem texturas BC desenhadas como RGBA16_UINT (formato 95), que é o caso que o RT_NARROW da 0.5.0 corrige na Mali.
- **#92** (Galaxy M53, Mali-G68 r49p1, 8 GB): o driver da Mali cancelou um job da GPU (`BASE_JD_EVENT_JOB_CANCELLED`). Antes disso o watchdog viu o jogo parado. A execução anterior terminou com sinal 6.
- **#88** (Xiaomi 2604FRK1EC, Mali-G1-Ultra): o log depois da correção com espaço mostra o heap em blocos falhando com errno 13. O mundo fica em 4-10 fps, com 1,5-2,5 GB de upload a cada 2 s.
- **#75** (POCO X8 Pro Max, Mali-G925): testou a PR #80 (13-25 fps, instável) e a 0.4.0 (parecida).

---

## #96 - inglês e chinês

Thanks for the log. Your Mali-G1-Ultra's driver can't map the game's memory where the game expects it, so TOTKDroid copies it to the GPU on the CPU: 1.1-1.7 GB every 2 seconds in your log. That's where the 2-10 fps comes from.

Two experimental modes may help. Please try them on **0.5.0-beta** (just released), one at a time, in **Driver variables** (separated by a space):

1. `LARECOMP_VK_MEMFD=1 LARECOMP_VK_MEMFD_AHB=3`: the game's memory in blocks the GPU shares. If it works, the log has a line starting with `[vk] game memory in blocks of Android hardware buffers` without "failed".
2. `LARECOMP_VK_HOST_IMPORT=1`: the GPU reads the game's memory directly. Your driver offers it, but it's off by default because another phone's driver failed with it.

Turn on **Save a log file**, play a minute on the Sky Island with each one, and attach both logs. If the game crashes or looks wrong, clear the box to go back. Neither has been tested on a real Mali-G1-Ultra yet.

感谢日志。你的 Mali-G1-Ultra 驱动无法把游戏内存映射到游戏需要的位置，所以 TOTKDroid 用 CPU 把它复制到 GPU：日志里每 2 秒 1.1-1.7 GB，这就是 2-10 帧的原因。

有两个实验性模式可能有帮助。请用刚发布的 **0.5.0-beta**，在 **Driver variables（驱动变量）** 里分别试一次（变量之间用空格分开）：

1. `LARECOMP_VK_MEMFD=1 LARECOMP_VK_MEMFD_AHB=3`：游戏内存放在 GPU 共享的内存块里。如果生效，日志里会有一行以 `[vk] game memory in blocks of Android hardware buffers` 开头、并且没有 "failed"。
2. `LARECOMP_VK_HOST_IMPORT=1`：GPU 直接读取游戏内存。你的驱动支持它，但默认关闭，因为另一款手机的驱动用它时出错。

打开 **Save a log file（保存日志文件）**，每种在空岛上玩一分钟，然后附上两份日志。如果游戏崩溃或画面不对，清空变量即可恢复。这两个模式都还没有在真正的 Mali-G1-Ultra 上测试过。

## #95 - inglês

Thank you for the detailed report, it's very useful.

- **Speed:** your log shows the block heap doing what it should: the GPU doesn't see the CPU's writes in that memory, so it stays in copy mode. 0.5.0 makes that check stricter (three rounds) after a POCO X7 Pro passed it by chance. Your driver also offers external host memory, which is off by default. Could you try `LARECOMP_VK_HOST_IMPORT=1` alone in Driver variables and send a Sky Island log? If it works, the `upload` figure in the `[vk] t=` lines should drop from ~2 GB per 2 s to a small number. It hasn't been tried on a real Mali yet, so clear it if anything breaks.
- **Dark sky dome and invisible title text:** noted. Your build already had the Mali narrow-target fix (the "color targets left out" lines are from the same change), so that isn't it. I can't reproduce either one with the Mali simulation on an Adreno, so for now these need a real Mali to trace. If you're up for it, an A/B with `LARECOMP_RT_NARROW=0 LARECOMP_DETACH=0 LARECOMP_BARRIER_FRAG=0` on the title screen would tell whether one of those three changes is involved.

## #94 - inglês e chinês

Thanks for testing! Two things in your log:

- The block heap mode failed at its start (`errno 13`): the driver's buffer handle has a read-only file first, and 0.4.0 took that one. **0.5.0-beta** picks the read-write file. Could you try 0.5.0 with the same `LARECOMP_VK_MEMFD=1 LARECOMP_VK_MEMFD_AHB=3` and send the log? Its line now says whether it worked, or why not.
- The crash after 26 minutes was in the game's own code (an address it read that doesn't exist). If it happened right as you used Ultrahand, that helps a lot: does it happen again the same way?

感谢测试！日志里有两点：

- 分块内存模式在开始时失败了（`errno 13`）：驱动的缓冲区句柄里第一个文件是只读的，0.4.0 用了它。**0.5.0-beta** 改为使用可读写的文件。可以用 0.5.0 和同样的 `LARECOMP_VK_MEMFD=1 LARECOMP_VK_MEMFD_AHB=3` 再试一次并发日志吗？那一行现在会写明是否成功，或者失败的原因。
- 26 分钟后的崩溃发生在游戏自己的代码里（读取了一个不存在的地址）。如果正好是在使用究极手的时候，这很有帮助：同样的操作还会再崩溃吗？

## #93 - inglês

Thanks for the screenshot and log. Two things to try:

1. **0.5.0-beta** changes how Mali stores some small integer render targets. Your log shows the game drawing compressed textures through exactly that kind of target (`drawn into as 95`), and on Mali that can turn their contents dark. Please check the same spot in the Depths with 0.5.0.
2. Your Driver variables worked this time, but the block mode failed at its start (`errno 13`). 0.5.0 fixes that step, so keep `LARECOMP_VK_MEMFD=1 LARECOMP_VK_MEMFD_AHB=3`.

If the ground is still black, please attach the new log and a screenshot. The Depths draw right on Adreno, so this looks Mali-only.

## #90 - inglês

Thanks for the log. The variables didn't take effect: the box got `LARECOMP_VK_MEMFD=1,LARECOMP_VK_MEMFD_AHB=3` with a comma, and the second one never started (my mistake in the 0.4.0 notes). In your later log in #93 they did start, but the mode failed at its first step. **0.5.0-beta** fixes both: it accepts the comma, and it opens the right file of the buffer.

About the crash: this log ran ~29 minutes and closed normally, and the run before it ended with the app swiped away while it used ~6 GB. When it crashes again, please open the game once more right away and attach `totkrecomp-log-previous.txt`: that's the log of the run that crashed, with the reason Android gives.

## #92 - português

Valeu pelos prints e pelo log! O fps a 0 olhando para certos ângulos é a GPU travando. No fim do log, o driver da Mali cancelou um trabalho da GPU (`BASE_JD_EVENT_JOB_CANCELLED`), e antes disso o jogo já estava parado esperando por ela.

Para ajudar a achar a causa:

1. Testa na **0.5.0-beta**. Ela muda algumas coisas na Mali: alvos inteiros estreitos, barreiras só de fragmento e alvos que não são desenhados ficando fora do passe.
2. Se ainda travar, tenta no mesmo lugar com **Vídeo > Sombras** desligado, e depois com a resolução de saída mais baixa. Assim dá para saber se é uma das passadas pesadas.
3. Manda o log e diz onde foi (um print do lugar ajuda).

E que bom que o BOTW está melhorando na Mali!

## #89 - chinês e inglês

感谢反馈！为了找出原因，需要日志：

1. 在设置里打开 **Save a log file（保存日志文件）**。
2. 游戏卡死后重新打开 TOTKDroid，然后附上 `totkrecomp-log.txt` 和 `totkrecomp-log-previous.txt`（卡死那一次的日志）。
3. 请告诉我手机型号，以及卡死前大概玩了多久。

刚发布的 **0.5.0-beta** 也可以试试。

Thanks for the report! To find the cause I need a log: turn on **Save a log file**, and after the freeze open TOTKDroid again and attach `totkrecomp-log.txt` and `totkrecomp-log-previous.txt` (the log of the run that froze). Please also say your phone model and roughly how long you played before it froze. 0.5.0-beta is out too, if you want to try it.

## #87 - inglês

Thanks! Unpacking an NSP or XCI needs your console's keys to decrypt it, and TOTKDroid stays out of keys and decryption on purpose: you bring your own dump, already decrypted. So a built-in extractor isn't planned.

Two things that help with the storage problem:

- The app can use the files where they are, with no copy into its own folder.
- The `romfs` can be a **single `romfs.bin` file** instead of its 180k files. If your dump tool can write the RomFS as one image, put it next to `exefs`.

## #83 - inglês

Not at all: 0.4.0-beta came out on 23/11 and 0.5.0-beta today (amiibo, the HUD at the screen's edges, less flickering scenery, and more). I'll close this one, thanks for asking!

## #82 - inglês

Thanks for the feedback. For now TOTKDroid is steadiest at **30 fps**: 60 and 40/45 are there for phones and places where they hold, but in heavy areas the CPU work of a frame still goes over their budget, and then it swings.

What helps on an 8 Elite:

- **Frame rate 30**, or **Auto** (60 where it holds, 30 when it doesn't).
- **Video > Hold 60 fps through short dips** (since 0.4.0), if you stay on 60.
- For heat: an **Output resolution** of 720p. Since 0.5.0-beta, at 1x the scene is drawn at that size too: on a POCO F7 Pro the phone went from 5.4 to 4.9 W at the same fps.

Steadier 40 fps is on the list. I'll keep this open.

## #75 - inglês

Thanks for testing both, and for the videos. Where things stand:

- **0.5.0-beta** is out with some of the Mali work, from Savage Wind Recomp's Mali branch: narrow integer targets, fragment-only pass barriers, and undrawn targets left out of passes. On a simulated Mali that was 20.6 against 18.6 fps.
- The Mali-G925's driver can share memory as Android hardware buffers. In 0.4.0 that mode failed at its first step (`errno 13`) on another G925 (#94), and 0.5.0 fixes that step. Could you try 0.5.0 with `LARECOMP_VK_MEMFD=1 LARECOMP_VK_MEMFD_AHB=3` in Driver variables and send the log? That's the change that would cut the CPU copies behind the 6-16 fps.
- PR #80 is still under review.

## #88 - inglês e chinês

Thanks for the new log. With the space the variables took effect, but the block mode failed at its first step (`errno 13`): your driver's buffer handle has a read-only file first, and 0.4.0 took that one. **0.5.0-beta** (out today) picks the read-write file, and it also accepts the comma.

Could you try 0.5.0 with `LARECOMP_VK_MEMFD=1 LARECOMP_VK_MEMFD_AHB=3`, and in a second run `LARECOMP_VK_HOST_IMPORT=1` alone? Your driver offers that one too: the GPU reads the game's memory directly. Attach both logs. Clear the box if anything breaks.

感谢新日志。用空格后变量生效了，但分块模式在第一步就失败了（`errno 13`）：你的驱动的缓冲区句柄里第一个文件是只读的，0.4.0 用了它。今天发布的 **0.5.0-beta** 改为使用可读写的文件，也接受逗号了。

可以用 0.5.0 先试 `LARECOMP_VK_MEMFD=1 LARECOMP_VK_MEMFD_AHB=3`，再单独试一次 `LARECOMP_VK_HOST_IMPORT=1` 吗？你的驱动也支持后者：GPU 直接读取游戏内存。请附上两份日志。如果出问题，清空变量即可恢复。
