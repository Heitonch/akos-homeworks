#define _POSIX_C_SOURCE 200809L
#include "common.h"

#include <arpa/inet.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define DEFAULT_PORT "5050"
#define DEFAULT_SIZE 5
#define DEFAULT_STAGES 3
#define DEFAULT_OPERATIONS 5
#define DEFAULT_MIN_VALUE 1
#define DEFAULT_MAX_VALUE 100
#define DEFAULT_DELAY_MS 100

typedef struct {
    struct sockaddr_in address;
    unsigned long long session, sequence;
    long long seen;
    char reply[IDZ5_LINE_SIZE];
    int id, closing;
    char role[16];
} Client;

typedef struct {
    int client_slot;
    int record_index;
} WaitingRead;

typedef struct {
    const char *bind_address;
    const char *port;
    ReadStrategy strategy;
    int size;
    int stages;
    int operations;
    int min_value;
    int max_value;
    int read_delay_ms;
    int preparation_delay_ms;
    int confirmation_delay_ms;
} ServerOptions;

typedef struct {
    int buffers[2][IDZ5_MAX_SIZE];
    int active_buffer;
    int version;
    int writing;
    int writer_slot;
    int writer_id;
    int next_stage;
    int pending_version;
    unsigned int random_state;
    unsigned long long reads;
    unsigned long long publications;
    unsigned long long completed_stages;
    unsigned long long aborted_writes;
    WaitingRead waiting[IDZ5_MAX_WAITERS];
    size_t waiting_count;
} Database;

static volatile sig_atomic_t stop_requested;
static Client peers[IDZ5_MAX_CLIENTS];
static int udp;
static unsigned long long event_number;

static void handle_signal(int number)
{
    (void)number;
    stop_requested = 1;
}

static long long now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void transmit(const Client *client, const char *body)
{
    char packet[768];
    int n = snprintf(packet, sizeof(packet), "%llu %llu %s",
                     client->session, client->sequence, body);
    if (n > 0 && (size_t)n < sizeof(packet))
        (void)sendto(udp, packet, (size_t)n, 0,
                     (const struct sockaddr *)&client->address, sizeof(client->address));
}

static void log_event(const char *format, ...)
{
    char event[IDZ5_LINE_SIZE];
    int prefix = snprintf(event, sizeof(event), "EVENT %llu ", ++event_number);
    va_list args;
    va_start(args, format);
    vsnprintf(event + prefix, sizeof(event) - (size_t)prefix, format, args);
    va_end(args);
    puts(event);
    for (int i = 0; i < IDZ5_MAX_CLIENTS; ++i)
        if (!peers[i].closing && strcmp(peers[i].role, "observer") == 0)
            transmit(&peers[i], event);
}

static void send_response(Client *client, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    vsnprintf(client->reply, sizeof(client->reply), format, args);
    va_end(args);
    transmit(client, client->reply);
}

static unsigned int next_random(Database *database)
{
    database->random_state = database->random_state * 1664525U + 1013904223U;
    return database->random_state;
}

static int compare_integers(const void *left, const void *right)
{
    int first = *(const int *)left;
    int second = *(const int *)right;
    return (first > second) - (first < second);
}

static int validate_options(const ServerOptions *options)
{
    if (options->size < 1 || options->size > IDZ5_MAX_SIZE ||
        options->stages < 1 || options->stages > options->size ||
        options->operations < 0 || options->min_value < 1 ||
        options->max_value < options->min_value ||
        options->read_delay_ms < 0 || options->preparation_delay_ms < 0 ||
        options->confirmation_delay_ms < 0) {
        fprintf(stderr, "Некорректные параметры сервера\n");
        return 0;
    }
    return 1;
}

static int parse_server_options(int argc, char **argv, ServerOptions *options)
{
    int index;

    *options = (ServerOptions){
        .bind_address = "0.0.0.0",
        .port = DEFAULT_PORT,
        .strategy = STRATEGY_READ_OLD,
        .size = DEFAULT_SIZE,
        .stages = DEFAULT_STAGES,
        .operations = DEFAULT_OPERATIONS,
        .min_value = DEFAULT_MIN_VALUE,
        .max_value = DEFAULT_MAX_VALUE,
        .read_delay_ms = DEFAULT_DELAY_MS,
        .preparation_delay_ms = DEFAULT_DELAY_MS,
        .confirmation_delay_ms = DEFAULT_DELAY_MS
    };

    for (index = 1; index < argc; ++index) {
        const char *argument = argv[index];
        const char *value;
        long parsed;

        if (index + 1 >= argc) {
            fprintf(stderr, "Для параметра %s требуется значение\n", argument);
            return 0;
        }
        value = argv[++index];

        if (strcmp(argument, "--bind") == 0) {
            options->bind_address = value;
        } else if (strcmp(argument, "--port") == 0) {
            if (!parse_integer(value, 1, 65535, &parsed)) return 0;
            options->port = value;
        } else if (strcmp(argument, "--strategy") == 0) {
            if (strcmp(value, "READ_OLD") == 0) options->strategy = STRATEGY_READ_OLD;
            else if (strcmp(value, "WAIT_NEW") == 0) options->strategy = STRATEGY_WAIT_NEW;
            else return 0;
        } else if (strcmp(argument, "--ops") == 0) {
            if (!parse_integer(value, 0, 1000000000L, &parsed)) return 0;
            options->operations = (int)parsed;
        } else if (strcmp(argument, "--stages") == 0) {
            if (!parse_integer(value, 1, IDZ5_MAX_SIZE, &parsed)) return 0;
            options->stages = (int)parsed;
        } else if (strcmp(argument, "--size") == 0) {
            if (!parse_integer(value, 1, IDZ5_MAX_SIZE, &parsed)) return 0;
            options->size = (int)parsed;
        } else if (strcmp(argument, "--min") == 0) {
            if (!parse_integer(value, 1, 2147483647L, &parsed)) return 0;
            options->min_value = (int)parsed;
        } else if (strcmp(argument, "--max") == 0) {
            if (!parse_integer(value, 1, 2147483647L, &parsed)) return 0;
            options->max_value = (int)parsed;
        } else if (strcmp(argument, "--read-ms") == 0) {
            if (!parse_integer(value, 0, 1000, &parsed)) return 0;
            options->read_delay_ms = (int)parsed;
        } else if (strcmp(argument, "--prep-ms") == 0) {
            if (!parse_integer(value, 0, 1000, &parsed)) return 0;
            options->preparation_delay_ms = (int)parsed;
        } else if (strcmp(argument, "--confirm-ms") == 0) {
            if (!parse_integer(value, 0, 1000, &parsed)) return 0;
            options->confirmation_delay_ms = (int)parsed;
        } else {
            fprintf(stderr, "Неизвестный параметр сервера: %s\n", argument);
            return 0;
        }
    }

    return validate_options(options);
}

static void initialize_database(Database *database, const ServerOptions *options)
{
    static const int initial_values[] = {2, 5, 8, 12, 19};
    int index;

    memset(database, 0, sizeof(*database));
    database->version = 1;
    database->writer_slot = -1;

    for (index = 0; index < options->size; ++index) {
        int value = index < 5 ? initial_values[index] : 20 + index;
        if (value < options->min_value) value = options->min_value;
        if (value > options->max_value) value = options->max_value;
        database->buffers[0][index] = value;
        database->buffers[1][index] = value;
    }
}

static void respond_to_read(Database *database, const ServerOptions *options,
                            Client *client, int record_index)
{
    (void)options;
    int value;
    int version;
    long long product;

    value = database->buffers[database->active_buffer][record_index];
    version = database->version;
    product = (long long)value * (record_index + 1);
    ++database->reads;

    (void)send_response(client, "DATA %d %d %d %d %lld",
                        version, record_index, value, record_index + 1, product);
    log_event("[Reader %d] версия=%d индекс=%d значение=%d запись=%d произведение=%lld",
              client->id, version, record_index, value, record_index + 1, product);
}

static void flush_waiting_reads(Database *database, const ServerOptions *options,
                                Client *clients)
{
    size_t index;

    for (index = 0; index < database->waiting_count; ++index) {
        int slot = database->waiting[index].client_slot;
        if (slot >= 0 && slot < IDZ5_MAX_CLIENTS && clients[slot].session && !clients[slot].closing) {
            respond_to_read(database, options, &clients[slot],
                            database->waiting[index].record_index);
        }
    }
    database->waiting_count = 0;
}

static void abort_write(Database *database, const ServerOptions *options,
                        Client *clients, const char *reason)
{
    if (!database->writing) {
        return;
    }

    log_event("[Writer %d] %s; версия %d сохранена",
              database->writer_id, reason, database->version);
    database->writing = 0;
    database->writer_slot = -1;
    ++database->aborted_writes;
    flush_waiting_reads(database, options, clients);
}

static void remove_client_waits(Database *database, int slot)
{
    size_t source;
    size_t destination = 0;

    for (source = 0; source < database->waiting_count; ++source) {
        if (database->waiting[source].client_slot != slot) {
            database->waiting[destination++] = database->waiting[source];
        }
    }
    database->waiting_count = destination;
}

static int parse_command_integer(const char *line, const char *prefix,
                                 long minimum, long maximum, long *value)
{
    size_t prefix_length = strlen(prefix);
    if (strncmp(line, prefix, prefix_length) != 0) {
        return 0;
    }
    return parse_integer(line + prefix_length, minimum, maximum, value);
}

static int parse_command_seed(const char *line, unsigned int *seed)
{
    long parsed;
    if (!parse_command_integer(line, "BEGIN ", 0, 4294967295L, &parsed)) {
        return 0;
    }
    *seed = (unsigned int)parsed;
    return 1;
}

static void register_client(Client *client, const char *line,
                           const ServerOptions *options, const Database *database)
{
    char role[16];
    int identifier;
    char extra;

    if (sscanf(line, "HELLO %15s %d %c", role, &identifier, &extra) != 2 || identifier < 0 ||
        (strcmp(role, "reader") != 0 && strcmp(role, "writer") != 0 &&
         strcmp(role, "observer") != 0)) {
        (void)send_response(client, "ERR handshake");
        client->closing = 1;
        return;
    }

    (void)snprintf(client->role, sizeof(client->role), "%s", role);
    client->id = identifier;
    (void)send_response(client, "WELCOME %d %d %d %d %d %d %d %d",
                        database->version, options->size,
                        options->strategy == STRATEGY_WAIT_NEW,
                        options->stages, options->operations,
                        options->read_delay_ms, options->preparation_delay_ms,
                        options->confirmation_delay_ms);
    log_event("[UDP] подключён клиент %s #%d", client->role, client->id);
}

static void process_command(Database *database, const ServerOptions *options,
                            Client *clients, int slot, const char *line)
{
    Client *client = &clients[slot];
    long parsed_index;
    unsigned int seed;

    if (strncmp(line, "READ ", 5) == 0) {
        if (!parse_command_integer(line, "READ ", 0, options->size - 1, &parsed_index) ||
            strcmp(client->role, "reader") != 0) {
            (void)send_response(client, "ERR index-or-role");
            return;
        }
        if (options->strategy == STRATEGY_WAIT_NEW && database->writing) {
            if (database->waiting_count == IDZ5_MAX_WAITERS) {
                (void)send_response(client, "ERR wait-queue-full");
                return;
            }
            database->waiting[database->waiting_count++] =
                (WaitingRead){.client_slot = slot, .record_index = (int)parsed_index};
            log_event("[Reader %d] ожидает публикации версии %d",
                      client->id, database->version + 1);
        } else {
            respond_to_read(database, options, client, (int)parsed_index);
        }
        return;
    }

    if (strncmp(line, "BEGIN ", 6) == 0 && parse_command_seed(line, &seed)) {
        if (strcmp(client->role, "writer") != 0) {
            (void)send_response(client, "ERR role");
        } else if (database->writing) {
            (void)send_response(client, "ERR busy");
        } else {
            database->writing = 1;
            database->writer_slot = slot;
            database->writer_id = client->id;
            database->pending_version = database->version + 1;
            database->next_stage = 0;
            database->random_state = seed == 0 ? 1U : seed;
            memcpy(database->buffers[1 - database->active_buffer],
                   database->buffers[database->active_buffer],
                   (size_t)options->size * sizeof(int));
            log_event("[Writer %d] начал подготовку версии %d",
                      client->id, database->pending_version);
            (void)send_response(client, "OK BEGIN %d", database->pending_version);
        }
        return;
    }

    if (strncmp(line, "STAGE ", 6) == 0) {
        if (!parse_command_integer(line, "STAGE ", 0, options->stages - 1, &parsed_index) ||
            !database->writing || database->writer_slot != slot ||
            parsed_index != database->next_stage) {
            (void)send_response(client, "ERR stage");
            return;
        }
        {
            int stage_index = (int)parsed_index;
            int first = (int)((long long)stage_index * options->size / options->stages);
            int last = (int)((long long)(stage_index + 1) * options->size / options->stages);
            int *working = database->buffers[1 - database->active_buffer];
            int position;

            for (position = first; position < last; ++position) {
                unsigned int range = (unsigned int)(options->max_value - options->min_value) + 1U;
                working[position] = options->min_value + (int)(next_random(database) % range);
            }
        }
        ++database->next_stage;
        ++database->completed_stages;
        log_event("[Writer %d] завершил стадию %d/%d",
                  database->writer_id, (int)parsed_index + 1, options->stages);
        (void)send_response(client, "OK STAGE %ld", parsed_index);
        return;
    }

    if (strcmp(line, "PUBLISH") == 0) {
        int *working = database->buffers[1 - database->active_buffer];
        int position;

        if (!database->writing || database->writer_slot != slot ||
            database->next_stage != options->stages) {
            (void)send_response(client, "ERR incomplete");
            return;
        }

        log_event("[Writer %d] подтверждает версию %d; начинается проверка",
                  database->writer_id, database->pending_version);
        qsort(working, (size_t)options->size, sizeof(int), compare_integers);
        for (position = 0; position < options->size; ++position) {
            if (working[position] < options->min_value ||
                working[position] > options->max_value ||
                (position > 0 && working[position - 1] > working[position])) {
                (void)send_response(client, "ERR validation");
                abort_write(database, options, clients, "проверка не пройдена");
                return;
            }
        }

        log_event("[Writer %d] проверка версии %d завершена успешно",
                  database->writer_id, database->pending_version);
        database->active_buffer = 1 - database->active_buffer;
        database->version = database->pending_version;
        ++database->publications;
        database->writing = 0;
        database->writer_slot = -1;
        log_event("[Writer %d] версия %d атомарно опубликована",
                  database->writer_id, database->version);
        (void)send_response(client, "OK PUBLISHED %d", database->version);
        flush_waiting_reads(database, options, clients);
        return;
    }

    if (strcmp(line, "ABORT") == 0) {
        if (database->writing && database->writer_slot == slot) {
            (void)send_response(client, "OK ABORT");
            abort_write(database, options, clients, "подготовка отменена");
        } else {
            (void)send_response(client, "ERR no-write");
        }
        return;
    }

    if (strcmp(line, "STATUS") == 0 && strcmp(client->role, "observer") == 0) {
        (void)send_response(client,
            "STATUS version=%d size=%d writing=%d writer=%d reads=%llu publications=%llu stages=%llu aborted=%llu strategy=%s",
            database->version, options->size, database->writing,
            database->writing ? database->writer_id : -1, database->reads, database->publications,
            database->completed_stages, database->aborted_writes,
            options->strategy == STRATEGY_WAIT_NEW ? "WAIT_NEW" : "READ_OLD");
        return;
    }

    if (strcmp(line, "QUIT") == 0) {
        (void)send_response(client, "BYE");
        log_event("[%s %d] завершил работу", client->role, client->id);
        client->closing = 1;
        return;
    }

    (void)send_response(client, "ERR command");
}

static int create_listener(const ServerOptions *options)
{
    struct sockaddr_in address;
    long port_number;
    int socket_fd;


    if (!parse_integer(options->port, 1, 65535, &port_number)) {
        fprintf(stderr, "Некорректный UDP-порт\n");
        return -1;
    }

    socket_fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (socket_fd < 0) {
        perror("socket");
        return -1;
    }


    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_port = htons((unsigned short)port_number);
    if (inet_pton(AF_INET, options->bind_address, &address.sin_addr) != 1) {
        fprintf(stderr, "Некорректный IPv4-адрес: %s\n", options->bind_address);
        close(socket_fd);
        return -1;
    }

    if (bind(socket_fd, (struct sockaddr *)&address, sizeof(address)) < 0) {
        perror("bind");
        close(socket_fd);
        return -1;
    }
    return socket_fd;
}

/* A waiting read keeps its sequence until publication or rollback supplies DATA. */
static void dispatch(Database *db, const ServerOptions *opts)
{
    char packet[768];
    Client source = {0};
    socklen_t len = sizeof(source.address);
    ssize_t n = recvfrom(udp, packet, sizeof(packet), 0,
                         (struct sockaddr *)&source.address, &len);
    int body = 0, vacant = -1;
    if (n <= 0 || (size_t)n == sizeof(packet) || memchr(packet, 0, (size_t)n)) return;
    packet[n] = 0;
    if (sscanf(packet, "%llu %llu %n", &source.session, &source.sequence, &body) != 2 ||
        !source.session || !source.sequence || !packet[body]) return;

    for (int i = 0; i < IDZ5_MAX_CLIENTS; ++i) {
        Client *c = &peers[i];
        if (!c->session && vacant < 0) vacant = i;
        if (c->session != source.session || c->address.sin_port != source.address.sin_port ||
            c->address.sin_addr.s_addr != source.address.sin_addr.s_addr) continue;
        c->seen = now_ms();
        if (c->sequence == source.sequence) {
            transmit(c, c->reply[0] ? c->reply : "WAIT");
            return;
        }
        /* QUIT may cancel a read whose DATA has not been produced yet. */
        if (c->closing || c->sequence + 1 != source.sequence ||
            (!c->reply[0] && strcmp(packet + body, "QUIT") != 0)) return;
        c->sequence = source.sequence;
        c->reply[0] = 0;
        process_command(db, opts, peers, i, packet + body);
        if (c->closing) {
            remove_client_waits(db, i);
            if (db->writing && db->writer_slot == i)
                abort_write(db, opts, peers, "писатель отключился");
        }
        return;
    }
    if (source.sequence == 1 && strncmp(packet + body, "HELLO ", 6) == 0 && vacant >= 0) {
        source.seen = now_ms();
        peers[vacant] = source;
        register_client(&peers[vacant], packet + body, opts, db);
    } else {
        transmit(&source, "ERR session");
    }
}

int main(int argc, char **argv)
{
    ServerOptions opts;
    static Database db;
    if (!parse_server_options(argc, argv, &opts)) return 2;
    initialize_database(&db, &opts);
    udp = create_listener(&opts);
    if (udp < 0) return 1;
    setvbuf(stdout, NULL, _IOLBF, 0);
    signal(SIGINT, handle_signal);
    signal(SIGTERM, handle_signal);
    printf("UDP %s:%s\n", opts.bind_address, opts.port);
    int status = 0;
    while (!stop_requested) {
        struct pollfd fd = {.fd = udp, .events = POLLIN};
        int ready = poll(&fd, 1, 150);
        if (ready < 0 && errno != EINTR) { perror("poll"); status = 1; break; }
        for (int i = 0; i < IDZ5_MAX_CLIENTS; ++i) {
            Client *c = &peers[i];
            if (!c->session || now_ms() - c->seen < 4500) continue;
            remove_client_waits(&db, i);
            if (db.writing && db.writer_slot == i)
                abort_write(&db, &opts, peers, "тайм-аут писателя");
            if (!c->closing) log_event("[%s %d] истёк срок сеанса", c->role, c->id);
            *c = (Client){0};
        }
        if (ready > 0 && (fd.revents & POLLIN)) dispatch(&db, &opts);
    }
    abort_write(&db, &opts, peers, "сервер завершает работу");
    log_event("stop version=%d reads=%llu publications=%llu stages=%llu aborted=%llu",
              db.version, db.reads, db.publications, db.completed_stages, db.aborted_writes);
    /* Retransmit STOP until acknowledgement or the shutdown deadline. */
    long long deadline = now_ms() + 1800;
    while (now_ms() < deadline) {
        int pending = 0;
        for (int i = 0; i < IDZ5_MAX_CLIENTS; ++i) {
            if (peers[i].session && !peers[i].closing) {
                transmit(&peers[i], "STOP");
                ++pending;
            }
        }
        if (!pending) break;
        struct pollfd p = {.fd = udp, .events = POLLIN};
        if (poll(&p, 1, 150) > 0) {
            struct sockaddr_in from;
            socklen_t len = sizeof(from);
            char packet[768], command[16];
            unsigned long long session, seq;
            ssize_t n = recvfrom(udp, packet, sizeof(packet)-1, 0, (struct sockaddr *)&from, &len);
            if (n <= 0) continue;
            packet[n] = 0;
            if (sscanf(packet, "%llu %llu %15s", &session, &seq, command) != 3 ||
                strcmp(command, "STOPPED") != 0) continue;
            for (int i = 0; i < IDZ5_MAX_CLIENTS; ++i) {
                if (peers[i].session == session && peers[i].address.sin_port == from.sin_port &&
                    peers[i].address.sin_addr.s_addr == from.sin_addr.s_addr)
                    peers[i].closing = 1;
            }
        }
    }
    close(udp);
    return status;
}
