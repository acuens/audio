# Acuens / audio

[English](README.md)

纯 C99 从零实现的音频输入输出引擎：播放、录音、录制系统正在播放的声音、格式转换。不用 miniaudio、PortAudio 或任何
SDK，连 libm 都不链接。一个静态库（`libacuens_audio.a`）、一个头文件（`include/acuens_audio.h`）、一个命令行程序
（`acuens-audio`，约 75 KB）和一个 WebAssembly 模块（`acuens_audio.wasm`，17 KB，零导入）。

* **Windows、Linux、macOS**：WASAPI、ALSA（背后可以是 PipeWire 或 PulseAudio）、CoreAudio，全部在运行时查找。程序在
  Windows 上只依赖 KERNEL32 与 C 运行库，在 Linux 上只依赖 libc.so.6（glibc 2.34 起）。
* **录制系统声音**：无需虚拟声卡即可回环录音。系统没有发声的时段可以按帧精确补上静音，录一小时就是一小时。
* **接口格式任意**：f32、s16、s24、s32、u8，8 至 384 kHz，1 至 8 声道，与设备本身的格式无关。
* **音频线程从不阻塞、从不分配内存**：无锁环形缓冲；供视频同步使用的时钟，随时给出此刻听到的是第几帧；每次断流都有计数。
* **拔掉耳机**：程序会收到通知；如果要求自动恢复，流会在现有设备上继续。
* **每个系统上都有虚拟声卡**：时间可以由测试手动推进，没有声卡也能测试音频代码，且每次结果相同。
* **处处逐位一致**：重采样（线性、三次、16 抽头加窗 sinc，位置数小时后仍然精确）、声道布局、抖动、电平表、限幅器与
  正弦发生器，用 GCC 或 Clang、在各个系统以及浏览器里得到完全相同的样本。
* **WAV 文件**：被截断的、流式的、恶意构造的、超过 4 GiB 的（RF64、BW64）都能正确处理。

## 使用

```sh
./build.sh build                                      # 生成 build/acuens-audio 与 build/libacuens_audio.a
acuens-audio devices
acuens-audio play voice.wav --volume 0.8
acuens-audio record talk.wav --duration 10 --rate 16000 --channels 1
acuens-audio record system.wav --loopback --silence   # 按 Ctrl+C 结束
acuens-audio convert in.wav out.wav --rate 44100 --format s16 --dither
acuens-audio tone --freq 1000 --duration 2
acuens-audio inspect in.wav --json
acuens-audio --selftest
```

加上 `--json` 后，每个命令只输出一行、一个 JSON 对象，出错时也一样。退出码：0 完成，1 失败，2 参数错误，3 没有设备或设备
已断开。全部选项与字段见 [skills/acuens-audio/SKILL.md](skills/acuens-audio/SKILL.md)。

C 接口示例见英文 [README](README.md)；全部接口及说明都在 [include/acuens_audio.h](include/acuens_audio.h)。

## 构建与测试

`./build.sh` 负责构建、测试与审计。它是纯 POSIX shell 脚本，需要 GCC 或 Clang；编译 WebAssembly 模块还需要带 wasm-ld 的
Clang；在 Windows 上使用 MSYS2 或 Git Bash 里的 MinGW-w64。测试自带一套模拟的声音系统，让每一次内存分配都失败一遍，故意
破坏文件，把模块与原生库逐位对比，并在 Linux 上经过 ASan、UBSan、LSan 与 TSan。

实现原理见 [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md)，参与开发见 [AGENTS.md](AGENTS.md)，更新记录见
[CHANGELOG.md](CHANGELOG.md)。

macOS 部分每次改动都会编译并检查，但只有手动启动 CI 中的对应任务时才会在真正的 Mac 上测试。

## 许可证

[MIT](LICENSE)
