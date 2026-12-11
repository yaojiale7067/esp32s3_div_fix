#ifndef SHELL_H
#define SHELL_H

/* 串口命令行：在串口上浏览 SD 卡（ls / cd / pwd / cat / sd）。
 * 只在没有进入任何功能界面（!feature_active）时读取串口，
 * 避免和 Tools → Serial Monitor 抢同一个 UART。 */
namespace SerialShell {
void begin();   // 打印横幅与第一个提示符
void poll();    // 在 loop() 里每轮调用，非阻塞
}  // namespace SerialShell

#endif  // SHELL_H
