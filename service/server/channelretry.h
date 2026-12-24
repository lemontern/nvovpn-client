#ifndef CHANNELRETRY_H
#define CHANNELRETRY_H

// NvoVPN: через сколько миллисекунд служба повторяет попытку открыть свой канал после очередной неудачи подряд
// (failuresInRow — сколько попыток подряд уже не удалось, считая последнюю). Паузы растут до минуты и дальше не
// меняются: каждая неудачная попытка оставляет в Qt один системный описатель, чаще повторять незачем.
inline int channelRetryDelayMs(int failuresInRow)
{
    static const int delaysMs[] = { 1000, 2000, 5000, 10000, 30000 };
    const int count = static_cast<int>(sizeof(delaysMs) / sizeof(delaysMs[0]));
    if (failuresInRow < 1) {
        return delaysMs[0];
    }
    return failuresInRow <= count ? delaysMs[failuresInRow - 1] : 60000;
}

#endif // CHANNELRETRY_H
