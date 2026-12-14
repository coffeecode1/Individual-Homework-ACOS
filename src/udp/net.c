#include "net.h"

#include <arpa/inet.h>
#include <errno.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

const char* const Sides[DIR_COUNT] = {"north", "east", "south", "west"};
volatile sig_atomic_t Stop;

// тут только ставим флаг, а само завершение идёт после выхода из цикла
static void OnSignal(int sig) {
    Stop = sig;
}

// считаем в миллисекундах
long long NowMs(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (long long)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

int UdpOpen(const char* ip, const char* port, int server) {
    // strtol разбирает порт, а inet_pton переводит строку с IP в адрес
    char* end;
    long number = strtol(port, &end, 10);
    struct sockaddr_in address = { .sin_family = AF_INET };
    if(!*port || *end || number < 1 || number > 65535 ||
       inet_pton(AF_INET, ip, &address.sin_addr) != 1) {
        errno = EINVAL;
        return -1;
    }
    // старший байт порта идёт первым
    address.sin_port = htons((unsigned short)number);

    struct sigaction sa = { .sa_handler = OnSignal };
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    // AF_INET - IPv4, SOCK_DGRAM - обмен отдельными пакетами по UDP
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if(fd == -1) return -1;
    // bind закрепляет за сервером IP и порт
    // connect у клиента запоминает адрес сервера и отсекает чужие пакеты
    int rc = server ? bind(fd, (struct sockaddr*)&address, sizeof(address))
                    : connect(fd, (struct sockaddr*)&address, sizeof(address));
    if(rc == 0) return fd;
    int error = errno;
    close(fd);
    errno = error;
    return -1;
}

int UdpSend(int fd, const struct sockaddr_in* to, const char* msg) {
    // сервер указывает кому отправить, у клиента адрес уже задан в connect
    size_t size = strlen(msg);
    // один вызов - один пакет, успешная отправка ещё не гарантирует доставку
    ssize_t sent = sendto(fd, msg, size, 0, (const struct sockaddr*)to, to ? sizeof(*to) : 0);
    return sent == (ssize_t)size ? 0 : -1;
}

// 1 - получили сообщение, 0 - ждём дальше, -1 это ошибка
int UdpRead(int fd, struct sockaddr_in* from, char* msg, int timeout) {
    // poll ждёт данные не дольше timeout мс, потом снова проверяем таймеры
    struct pollfd socket = { .fd = fd, .events = POLLIN };
    int ready = poll(&socket, 1, timeout);
    if(ready == -1 && errno == EINTR) return 0;
    if(ready <= 0) return ready;

    // recvfrom заодно запишет в from адрес и порт отправителя
    socklen_t len = sizeof(*from);
    ssize_t size = recvfrom(fd, msg, PACKET_SIZE, 0, (struct sockaddr*)from, from ? &len : NULL);
    if(size == -1) return errno == EINTR ? 0 : -1;
    // отбрасываем пустые, слишком длинные пакеты и строки с нулём внутри
    if(!size || size == PACKET_SIZE || memchr(msg, 0, size)) return 0;
    msg[size] = 0;
    return 1;
}
