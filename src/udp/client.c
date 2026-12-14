#include "net.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef UDP_OBSERVER
// по настройкам из TICK решаем кто прибыл с нашей стороны
static int Answer(int fd, int dir, const char* msg) {
    int tick, carRate, pedRate, emergencyRate, allowed;
    unsigned seed;
    if(sscanf(msg, "TICK %d %d %d %d %d %u", &tick, &carRate, &pedRate,
              &emergencyRate, &allowed, &seed) != 6) return -1;

    // если сервер спросит ещё раз то получим такой же ответ
    srand(seed + dir + (unsigned)tick * 31u);

    // собираем разрешённые повороты/направления и потом выбираем 1 из них
    int turns[TURN_COUNT], count = 0;
    for(int t = 0; t < TURN_COUNT; ++t)
        if(allowed & (1 << t)) turns[count++] = t;
    int turn = -1, emergency = 0; // -1 значит, что машина не приехала
    if(rand() % 100 < carRate && count) {
        turn = turns[rand() % count];
        emergency = rand() % 100 < emergencyRate;
    }
    int ped = rand() % 100 < pedRate;
    char reply[80];
    snprintf(reply, sizeof(reply), "ARRIVE %d %d %d %d", tick, turn, emergency, ped);
    const char* maneuvers[] = {"нет машины", "налево", "прямо", "направо"};
    dprintf(1, "[t=%d] %s: %s%s, пешеход: %s\n", tick, Sides[dir],
            emergency ? "экстренная машина " : "", maneuvers[turn + 1], ped ? "есть" : "нет");
    return UdpSend(fd, NULL, reply);
}
#endif

int main(int argc, char** argv) {
#ifdef UDP_OBSERVER
    if(argc != 3) {
        dprintf(2, "Запуск: %s IP ПОРТ\n", argv[0]);
        return 1;
    }
    const char* hello = "WATCH";
    int lastTick = -1;
#else
    int dir = 0;
    if(argc == 4)
        while(dir < DIR_COUNT && strcmp(argv[3], Sides[dir])) ++dir;
    if(argc != 4 || dir == DIR_COUNT) {
        dprintf(2, "Запуск: %s IP ПОРТ north|east|south|west\n", argv[0]);
        return 1;
    }
    char hello[32];
    snprintf(hello, sizeof(hello), "WORK %d", dir);
#endif
    int fd = UdpOpen(argv[1], argv[2], 0);
    if(fd == -1) {
        perror("UDP");
        return 1;
    }
    long long nextHello = 0, lastReply = NowMs();
    int failed = 0;
    while(!Stop) {
        // даже на паузе сообщаем серверу, что мы здесь
        if(NowMs() >= nextHello) {
            if(UdpSend(fd, NULL, hello) == -1) {
                perror("Отправка");
                failed = 1;
                break;
            }
            nextHello = NowMs() + HEARTBEAT_MS;
        }
        char msg[PACKET_SIZE];
        int rc = UdpRead(fd, NULL, msg, 200);
        // если сервер пропал без END, не ждём его бесконечно
        if(rc == -1 || NowMs() - lastReply > 2 * TIMEOUT_MS) {
            dprintf(2, "Сервер не отвечает\n");
            failed = 1;
            break;
        }
        if(!rc) continue;
        lastReply = NowMs();
        if(!strcmp(msg, "OK")) continue;
        if(!strncmp(msg, "ERROR ", 6)) {
            dprintf(2, "%s\n", msg);
            failed = 1;
            break;
        }
#ifdef UDP_OBSERVER
        // старый лог о состоянии перекрестка мог прийти позже нового
        int tick;
        if(sscanf(msg, "СОСТОЯНИЕ t=%d", &tick) == 1) {
            if(tick <= lastTick) continue;
            lastTick = tick;
        }
#else
        if(!strncmp(msg, "TICK ", 5)) {
            if(Answer(fd, dir, msg) == -1) {
                failed = 1;
                break;
            }
            continue;
        }
#endif
        dprintf(1, "%s\n", msg);
        if(!strncmp(msg, "END ", 4)) break;
    }
    // Ctrl+C освобождает место, при END подтверждаем остановку
    UdpSend(fd, NULL, "finished");
    close(fd);
    return failed;
}
