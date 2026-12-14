#include "net.h"
#include "../view.h"

#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define MAX_CLIENTS 64
#define RETRY_MS 200

typedef struct Peer {
    struct sockaddr_in address;
    long long expires; // 0 - место свободно
} Peer;

typedef struct Arrival {
    int ready;
    int turn, emergency, ped;
} Arrival;

typedef struct Server {
    int fd;
    Crossroad cr;
    Peer peers[MAX_CLIENTS]; // первые четыре места для сторон, остальные для наблюдателей
    Arrival arrivals[DIR_COUNT];
    int waiting;
    int retries, ignored;
} Server;

static void Send(const Server* s, int i, const char* text) {
    UdpSend(s->fd, &s->peers[i].address, text);
}

// общую ленту отправляем только наблюдателям
static void Broadcast(const Server* s, const char* text) {
    for(int i = DIR_COUNT; i < MAX_CLIENTS; ++i)
        if(s->peers[i].expires) Send(s, i, text);
}

// сразу пишем событие в журнал, даже если его сейчас никто не смотрит
static void Event(const char* msg, void* data) {
    Server* s = data;
    char line[PACKET_SIZE];
    snprintf(line, sizeof(line), "[t=%04d] %s", s->cr.t, msg);
    dprintf(ViewLogFd(), "%s\n", line);
    if(s->cr.cfg->visual) dprintf(1, "%s\n", line);
    Broadcast(s, line);
}

static void SideInfo(const Crossroad* cr, int d, char* line, size_t size) {
    int f = FlowIndex(d, 0);
    snprintf(line, size, "%s: Л %c/%d, П %c/%d, Пр %c/%d, пешеходы %c/%d",
             Sides[d], ControllerSignal(cr, f), cr->flows[f].size,
             ControllerSignal(cr, f + 1), cr->flows[f + 1].size,
             ControllerSignal(cr, f + 2), cr->flows[f + 2].size,
             ControllerPedSignal(cr), cr->walks[d].size);
}

// все состояние перекрестка отправляем одним пакетом
static void Snapshot(const Server* s, int index) {
    const Crossroad* cr = &s->cr;
    const Stats* st = &cr->stats;
    char sides[DIR_COUNT][160], line[PACKET_SIZE];
    for(int d = 0; d < DIR_COUNT; ++d)
        SideInfo(cr, d, sides[d], sizeof(sides[d]));
    snprintf(line, sizeof(line),
             "СОСТОЯНИЕ t=%d, фаза %s, %s, зона %d, кнопка %d\n%s\n%s\n%s\n%s\n"
             "Пропущено/прибыло: авто %d/%d, пешеходы %d/%d, отказы %d, нарушения %d\n"
             "Среднее ожидание: авто %.2f, пешеходы %.2f, включений фаз %d",
             cr->t, cr->cfg->phases[cr->ctrl.phase].name,
             cr->ctrl.state == GREEN ? "зелёный" : "переходный интервал",
             cr->zone.count, cr->ctrl.pedRequest, sides[0], sides[1], sides[2], sides[3],
             st->carsPassed, st->carsArrived, st->pedsPassed, st->pedsArrived,
             st->carsRefused + st->pedsRefused, st->violations,
             st->carsPassed ? (double)st->carDelay / st->carsPassed : 0,
             st->pedsPassed ? (double)st->pedDelay / st->pedsPassed : 0, st->phaseSwitches);
    if(index < 0) Broadcast(s, line);
    else Send(s, index, line);
}

// на одном компьютере может быть несколько клиентов, поэтому сравниваем и порты
static int FindPeer(const Server* s, const struct sockaddr_in* from) {
    for(int i = 0; i < MAX_CLIENTS; ++i) {
        const Peer* peer = &s->peers[i];
        if(peer->expires && peer->address.sin_port == from->sin_port &&
           peer->address.sin_addr.s_addr == from->sin_addr.s_addr) return i;
    }
    return -1;
}

static void Leave(Server* s, int i) {
    s->peers[i].expires = 0;
    // ответ этой стороны за текущий такт оставляем
    if(i < DIR_COUNT) EventOut(NULL, "СЕТЬ: %s отключился, ждём клиента", Sides[i]);
}

static void Receive(Server* s, const struct sockaddr_in* from, const char* msg) {
    int i = FindPeer(s, from);
    if(!strcmp(msg, "finished")) {
        if(i >= 0) Leave(s, i);
        return;
    }
    // WATCH - наблюдатель, work 0,1,2,3 - одна из четырёх сторон
    int watch = !strcmp(msg, "WATCH");
    int work = !strncmp(msg, "WORK ", 5) && strlen(msg) == 6 && msg[5] >= '0' && msg[5] <= '3';
    if(watch || work) {
        int slot = work ? msg[5] - '0' : DIR_COUNT;
        if(watch && i >= DIR_COUNT) slot = i;
        else if(watch)
            while(slot < MAX_CLIENTS && s->peers[slot].expires) ++slot;
        if(slot == MAX_CLIENTS || (i != -1 && i != slot) ||
           (s->peers[slot].expires && slot != i)) {
            UdpSend(s->fd, from, "ERROR роль занята или нет свободных мест");
            return;
        }
        // если клиент уже знаком, просто продлеваем ему время
        s->peers[slot] = (Peer){ *from, NowMs() + TIMEOUT_MS };
        Send(s, slot, "OK");
        if(watch) {
            Snapshot(s, slot);
            if(i == -1) {
                for(int d = 0; d < DIR_COUNT; ++d) {
                    if(s->peers[d].expires) continue;
                    char line[80];
                    snprintf(line, sizeof(line), "Ждём клиента %s", Sides[d]);
                    Send(s, slot, line);
                }
            }
        } else if(i == -1) {
            EventOut(NULL, "СЕТЬ: подключился %s", Sides[slot]);
        }
        return;
    }
    if(i < 0 || i >= DIR_COUNT) return;
    // ARRIVE содержит такт, манёвр и два флага - экстренная машина и пешеход
    long long tick;
    int used = 0;
    Arrival a = { .ready = 1 };
    if(sscanf(msg, "ARRIVE %10lld %2d %2d %2d%n", &tick, &a.turn, &a.emergency, &a.ped, &used) != 4 ||
       msg[used] || a.turn < -1 || a.turn >= TURN_COUNT ||
       a.emergency < 0 || a.emergency > 1 || a.ped < 0 || a.ped > 1 ||
       (a.turn == -1 && a.emergency) ||
       (a.turn >= 0 && !s->cr.cfg->allowed[FlowIndex(i, a.turn)])) return;
    // повторный и старый ответ в очередь не попадают
    if(!s->waiting || tick != s->cr.t || s->arrivals[i].ready) {
        ++s->ignored;
        return;
    }
    s->arrivals[i] = a;
    s->peers[i].expires = NowMs() + TIMEOUT_MS;
}

static void Request(Server* s, int d) {
    const Config* cfg = s->cr.cfg;
    // каждый бит отвечает за один манёвр: налево, прямо, направо
    int allowed = 0;
    for(int t = 0; t < TURN_COUNT; ++t)
        if(cfg->allowed[FlowIndex(d, t)]) allowed |= 1 << t;
    char msg[128];
    // настройки идут вместе с тактом, поэтому клиент может запуститься заново
    snprintf(msg, sizeof(msg), "TICK %d %d %d %d %d %u", s->cr.t, cfg->carRate[d],
             cfg->pedRate, cfg->emergencyRate, allowed, cfg->seed);
    Send(s, d, msg);
}

static void Tick(Server* s) {
    Crossroad* cr = &s->cr;
    // порядок сторон один и тот же, даже если пакеты пришли вразнобой
    for(int d = 0; d < DIR_COUNT; ++d) {
        Arrival a = s->arrivals[d];
        if(a.turn >= 0) CarArrive(cr, d, a.turn, a.emergency);
        if(a.ped) PedArrive(cr, d);
    }
    LeaveStep(cr, -1);
    ControllerStep(cr);
    for(int d = 0; d < DIR_COUNT; ++d) EnterDirection(cr, d);
    CheckInvariants(cr);
    ++cr->t;
    Snapshot(s, -1);
    for(int d = 0; d < DIR_COUNT; ++d) {
        char line[160];
        SideInfo(cr, d, line, sizeof(line));
        Send(s, d, line);
    }
}

static const char* Run(Server* s) {
    const Config* cfg = s->cr.cfg;
    long long next = 0;
    while(!Stop) {
        long long now = NowMs();
        // если клиент закрылся без finished, то поймем это если выйдет время
        for(int i = 0; i < MAX_CLIENTS; ++i)
            if(s->peers[i].expires && now >= s->peers[i].expires) Leave(s, i);

        int connected = 0, replies = 0;
        for(int d = 0; d < DIR_COUNT; ++d) {
            if(s->peers[d].expires) ++connected;
            replies += s->arrivals[d].ready;
        }
        if(connected == DIR_COUNT && replies == DIR_COUNT) {
            Tick(s);
            memset(s->arrivals, 0, sizeof(s->arrivals));
            s->waiting = 0;
            if(!cfg->infinite && cfg->participants > 0 && CrossroadPassed(&s->cr) >= cfg->participants)
                return "пропущено заданное число участников";
            if(!cfg->infinite && cfg->duration > 0 && s->cr.t >= cfg->duration)
                return "закончился период наблюдения";
            next = NowMs() + cfg->delayMs;
            continue;
        }
        // если ответ потерялся, спрашиваем ещё раз только эту сторону
        if(connected == DIR_COUNT && now >= next) {
            for(int d = 0; d < DIR_COUNT; ++d) {
                if(s->arrivals[d].ready) continue;
                if(s->waiting) ++s->retries;
                Request(s, d);
            }
            s->waiting = 1;
            next = now + RETRY_MS;
        }
        struct sockaddr_in from;
        char msg[PACKET_SIZE];
        int timeout = connected == DIR_COUNT && next - now < 100 ? (int)(next - now) : 100;
        int rc = UdpRead(s->fd, &from, msg, timeout);
        if(rc < 0) return NULL;
        if(rc > 0) Receive(s, &from, msg);
    }
    return "прервано пользователем";
}

// повторяем END, пока клиенты не ответят finished или не пройдёт секунда
static void Finish(Server* s, const char* reason) {
    char end[256];
    snprintf(end, sizeof(end), "END %s", reason);
    long long until = NowMs() + 1000, next = 0;
    while(NowMs() < until) {
        if(NowMs() >= next) {
            int active = 0;
            for(int i = 0; i < MAX_CLIENTS; ++i) {
                if(!s->peers[i].expires) continue;
                Send(s, i, end);
                ++active;
            }
            if(!active) break;
            next = NowMs() + RETRY_MS;
        }
        char msg[PACKET_SIZE];
        struct sockaddr_in from;
        int rc = UdpRead(s->fd, &from, msg, 50);
        if(rc == -1) break;
        if(rc && !strcmp(msg, "finished")) {
            int i = FindPeer(s, &from);
            if(i >= 0) s->peers[i].expires = 0;
        }
    }
}

int main(int argc, char** argv) {
    if(argc < 3) {
        dprintf(2, "Запуск: %s IP ПОРТ [параметры модели]\n", argv[0]);
        return 1;
    }
    const char* ip = argv[1];
    const char* port = argv[2];
    argv[2] = argv[0];
    Config cfg;
    int rc = ConfigParseArgs(&cfg, argc - 2, argv + 2);
    if(rc != 0) return rc < 0;
    if(ConfigValidate(&cfg)) return 1;
    if(cfg.delayMs < 0 || cfg.duration < 0 || cfg.participants < 0 ||
       (!cfg.infinite && !cfg.duration && !cfg.participants)) {
        dprintf(2, "Проверьте задержку и условия завершения\n");
        return 1;
    }

    Server server = {0};
    server.fd = UdpOpen(ip, port, 1);
    if(server.fd == -1) {
        perror("UDP");
        return 1;
    }
    if(ViewOpenLog(cfg.logFile) == -1) {
        close(server.fd);
        return 1;
    }
    ConfigPrint(&cfg, ViewLogFd());
    ViewSetEventSink(Event, &server);
    CrossroadInit(&server.cr, &cfg);
    dprintf(1, "UDP READY %s %s\n", ip, port);
    const char* reason = Run(&server);
    if(!reason) perror("Приём UDP");
    const char* result = reason ? reason : "ошибка обмена";
    Finish(&server, result);
    ViewStats(&server.cr, result);
    char stats[200];
    snprintf(stats, sizeof(stats), "UDP: повторных запросов %d, пропущено старых и повторных ответов %d\n",
             server.retries, server.ignored);
    dprintf(1, "%s", stats);
    dprintf(ViewLogFd(), "%s", stats);
    ViewCloseLog();
    close(server.fd);
    return !reason;
}
