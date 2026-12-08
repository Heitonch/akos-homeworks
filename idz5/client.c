#define _POSIX_C_SOURCE 200809L
#include "client_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t stop_requested;

static void handle_signal(int signal_number)
{
    (void)signal_number;
    stop_requested = 1;
}

void client_install_signal_handlers(void)
{
    struct sigaction action;

    stop_requested = 0;
    memset(&action, 0, sizeof(action));
    action.sa_handler = handle_signal;
    sigemptyset(&action.sa_mask);
    (void)sigaction(SIGINT, &action, NULL);
    (void)sigaction(SIGTERM, &action, NULL);
    action.sa_handler = SIG_IGN;
    (void)sigaction(SIGPIPE, &action, NULL);
}

int client_should_stop(void)
{
    return stop_requested != 0;
}

static unsigned long long session, sequence, last_event;
static int active_fd = -1;
static int server_stopped;

static long long now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/* Return 1 for the requested reply, 2 for a pending read, 0 for an event. */
static int receive_packet(int fd, char *response, size_t capacity)
{
    char packet[768];
    unsigned long long token, seq, event;
    int pos = 0;
    ssize_t n = recv(fd, packet, sizeof(packet), 0);
    if (n <= 0) return -1;
    if ((size_t)n == sizeof(packet)) return 0;
    packet[n] = 0;
    if (sscanf(packet, "%llu %llu %n", &token, &seq, &pos) != 2 || token != session) return 0;
    const char *body = packet + pos;
    if (strcmp(body, "STOP") == 0) {
        char ack[96];
        int len = snprintf(ack, sizeof(ack), "%llu %llu STOPPED", session, seq);
        (void)send(fd, ack, (size_t)len, 0);
        server_stopped = 1;
        puts("Сервер завершает работу");
        stop_requested = 1;
        return -1;
    }
    if (sscanf(body, "EVENT %llu", &event) == 1) {
        if (event > last_event) {
            if (last_event && event != last_event + 1)
                printf("Пропущены события %llu–%llu\n", last_event + 1, event - 1);
            puts(body);
            last_event = event;
        }
        return 0;
    }
    if (seq != sequence || !response) return 0;
    if (strcmp(body, "WAIT") == 0) return 2;
    if (strlen(body) >= capacity) return -1;
    strcpy(response, body);
    return 1;
}

void client_sleep_ms(int milliseconds)
{
    long long end = now_ms() + milliseconds;
    int remaining;
    while (!stop_requested && (remaining = (int)(end - now_ms())) > 0) {
        struct pollfd fd = {.fd = active_fd, .events = POLLIN};
        if (poll(&fd, 1, remaining) > 0 && receive_packet(active_fd, NULL, 0) < 0) break;
    }
}

int client_request(int fd, const char *command, char *response, size_t capacity)
{
    char packet[768];
    int n = snprintf(packet, sizeof(packet), "%llu %llu %s", session, ++sequence, command);
    if (n <= 0 || (size_t)n >= sizeof(packet)) return 0;
    for (int attempts = 0; attempts < 12 && !stop_requested; ++attempts) {
        if (send(fd, packet, (size_t)n, 0) != n) return 0;
        long long end = now_ms() + 200;
        int remaining;
        while (!stop_requested && (remaining = (int)(end - now_ms())) > 0) {
            struct pollfd p = {.fd = fd, .events = POLLIN};
            if (poll(&p, 1, remaining) <= 0) break;
            int result = receive_packet(fd, response, capacity);
            if (result == 1) return 1;
            if (result < 0) return 0;
            if (result == 2) attempts = 0;
        }
    }
    return 0;
}

void client_close(int fd)
{
    if (stop_requested && !server_stopped) {
        char packet[96];
        int n = snprintf(packet, sizeof(packet), "%llu %llu QUIT", session, ++sequence);
        (void)send(fd, packet, (size_t)n, 0);
    }
    close(fd);
}

int client_start(const char *role, const ClientOptions *options,
                 int *socket_fd, int *database_size, int *stages,
                 int *default_operations, int *read_delay_ms,
                 int *preparation_delay_ms, int *confirmation_delay_ms)
{
    char command[IDZ5_LINE_SIZE];
    char response[IDZ5_LINE_SIZE];
    int version;
    int strategy;
    int connected_fd;

    connected_fd = connect_to_server(options->host, options->port);
    if (connected_fd < 0) {
        return 0;
    }

    int random_fd = open("/dev/urandom", O_RDONLY);
    if (random_fd < 0 || read(random_fd, &session, sizeof(session)) != sizeof(session)) {
        if (random_fd >= 0) close(random_fd);
        close(connected_fd);
        return 0;
    }
    close(random_fd);
    if (!session) session = 1;
    active_fd = connected_fd;
    (void)snprintf(command, sizeof(command), "HELLO %s %d", role, options->id);
    if (!client_request(connected_fd, command, response, sizeof(response)) ||
        sscanf(response, "WELCOME %d %d %d %d %d %d %d %d",
               &version, database_size, &strategy, stages,
               default_operations, read_delay_ms, preparation_delay_ms,
               confirmation_delay_ms) != 8) {
        fprintf(stderr, "Не удалось выполнить регистрацию клиента\n");
        close(connected_fd);
        return 0;
    }

    (void)version;
    (void)strategy;
    *socket_fd = connected_fd;
    printf("[%s %d] подключение установлено: %s:%s\n",
           role, options->id, options->host, options->port);
    return 1;
}
