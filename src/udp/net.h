#ifndef UDP_NET_H
#define UDP_NET_H

#include <netinet/in.h>
#include <signal.h>
#include "../config.h"

#define PACKET_SIZE 1400 // оставляем один байт под конец строки
#define HEARTBEAT_MS 1000 // как часто клиент напоминает о себе
#define TIMEOUT_MS 4000 // сколько сервер ждёт пакет от клиента

extern const char* const Sides[DIR_COUNT];
extern volatile sig_atomic_t Stop;

int UdpOpen(const char* ip, const char* port, int server);
int UdpSend(int fd, const struct sockaddr_in* to, const char* msg);
int UdpRead(int fd, struct sockaddr_in* from, char* msg, int timeout);
long long NowMs(void);

#endif
