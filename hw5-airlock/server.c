#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "model.h"
#include "net.h"

#define MAX_CLIENTS 128
#define QUEUE_SIZE 128
#define LINE_SIZE 1200
enum Role { ROLE_UNKNOWN, ROLE_PERSON, ROLE_OBSERVER };
enum Phase {
    PHASE_IDLE = -1,
    PHASE_PREPARE,
    PHASE_OPEN_ENTRY,
    PHASE_BOARD,
    PHASE_CLOSE_ENTRY,
    PHASE_CHANGE_PRESSURE,
    PHASE_OPEN_EXIT,
    PHASE_EXIT,
    PHASE_CLOSE_EXIT,
    PHASE_COMPLETE
};

struct Connection {
    bool active;
    int role, person;
    struct sockaddr_in address;
    char token[33];
    char output[QUEUE_SIZE][LINE_SIZE];
    int first, queued, sequence;
    long long heard, sent;
};
static char server_token[33];
static bool shutting_down;
struct Model model;
static struct Connection clients[MAX_CLIENTS];
static int log_fd, listener;
static long long began, due;
static int group[MAX_GROUP_SIZE], group_size, phase = PHASE_IDLE;
static int direction, sequence, pending[MAX_PEOPLE];
static bool acknowledged[MAX_PEOPLE], finished, failed;

static const char* location_name(enum Location location) {
    if (location == LOCATION_CHAMBER) return "chamber";
    if (location == LOCATION_SPACE) return "space";
    return "station";
}

static const char* status_name(enum RequestState state) {
    if (state == REQUEST_WAITING) return "waiting";
    if (state == REQUEST_ACTIVE) return "active";
    if (state == REQUEST_DONE) return "done";
    if (state == REQUEST_INTERRUPTED) return "interrupted";
    return "not-arrived";
}

static const char* direction_name(enum Direction value) {
    if (value == DIRECTION_TO_STATION) return "to-station";
    return "to-space";
}

static const char* device_name(int kind) {
    if (kind == 0) return "inner-door";
    if (kind == 1) return "outer-door";
    return "pressure-system";
}

static void disconnect_client(int index) {
    clients[index].active = false;
    clients[index].queued = 0;
}

static void queue_line(int index, const char *line) {
    struct Connection *client = &clients[index];
    if (!client->active) return;
    if (client->queued == QUEUE_SIZE || strlen(line) >= LINE_SIZE) {
        disconnect_client(index);
        return;
    }
    int position = (client->first + client->queued) % QUEUE_SIZE;
    strcpy(client->output[position], line);
    client->queued++;
}

static void event(int person, const char* format, ...) {
    char text[1024], line[1200];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    snprintf(line, sizeof(line), "EVENT %lld %s\n", now_ms() - began, text);
    if (dprintf(log_fd, "%s", line) < 0) {
        perror("Write log");
        failed = true;
    }
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i].role == ROLE_OBSERVER ||
            (person >= 0 && clients[i].role == ROLE_PERSON &&
             clients[i].person == person))
            queue_line(i, line);
    }
}

static void snapshot(int index) {
    char line[256];
    struct Airlock* a = &model.chamber;
    snprintf(line, sizeof(line),
             "STATE inside=%d capacity=%d pressure=%d inner=%d outer=%d air=%d "
             "energy=%d safe=%d\n",
             a->people_inside, a->capacity, a->pressure.value, a->inner.open,
             a->outer.open, a->air, a->energy, is_airlock_safe(*a));
    queue_line(index, line);
    for (int i = 0; i < model.total; i++) {
        struct Person* p = &model.persons[i];
        snprintf(line, sizeof(line),
                 "PERSON id=%d location=%s status=%s direction=%s\n", p->id,
                 location_name(p->location), status_name(p->request_state),
                 direction_name(p->direction));
        queue_line(index, line);
    }
}

static void send_command(int index, int person) {
    char line[128];
    const char* action = "BOARD";
    if (phase == PHASE_EXIT) action = "EXIT";
    snprintf(line, sizeof(line), "COMMAND %d %s\n", pending[person], action);
    queue_line(index, line);
}

static bool same_peer(const struct Connection *client, const struct sockaddr_in *address, const char *token) {
    return client->active && client->address.sin_addr.s_addr == address->sin_addr.s_addr &&
        client->address.sin_port == address->sin_port && strcmp(client->token, token) == 0;
}

static void reply(int index, const char *kind) {
    char packet[160];
    snprintf(packet, sizeof(packet), "%s %s %s", kind, clients[index].token, server_token);
    send_packet(listener, &clients[index].address, packet);
}

static void register_client(const struct sockaddr_in *address, const char *token, const char *role, const char *id_text) {
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (same_peer(&clients[i], address, token)) {
            clients[i].heard = now_ms();
            reply(i, "W");
            return;
        }
    }
    if (shutting_down) return;
    int person = -1;
    int new_role = ROLE_OBSERVER;
    if (strcmp(role, "PERSON") == 0) {
        int id;
        if (!number(id_text, 1, 2147483647, &id)) return;
        for (int i = 0; i < model.total; i++) if (model.persons[i].id == id) person = i;
        if (person < 0) return;
        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (clients[i].active && clients[i].role == ROLE_PERSON && clients[i].person == person) return;
        }
        new_role = ROLE_PERSON;
    } else if (strcmp(role, "WATCH") != 0 || strcmp(id_text, "0") != 0) return;
    int slot = -1;
    for (int i = 0; i < MAX_CLIENTS; i++) if (!clients[i].active) { slot = i; break; }
    if (slot < 0) return;
    struct Connection *client = &clients[slot];
    memset(client, 0, sizeof(*client));
    client->active = true;
    client->role = new_role;
    client->person = person;
    client->address = *address;
    strcpy(client->token, token);
    client->heard = now_ms();
    client->sequence = 1;
    reply(slot, "W");
    if (new_role == ROLE_OBSERVER) snapshot(slot);
    else {
        event(person, "Person %d connected; location=%s status=%s", model.persons[person].id,
            location_name(model.persons[person].location), status_name(model.persons[person].request_state));
        if (pending[person] && !acknowledged[person]) send_command(slot, person);
        if (model.persons[person].request_state == REQUEST_DONE) queue_line(slot, "DONE\n");
    }
}

static void receive_packet(char *packet, const struct sockaddr_in *address) {
    char kind[8], token[33], session[33], value[40], extra;
    if (sscanf(packet, "%7s %32s %32s %39s %c", kind, token, session, value, &extra) != 4) return;
    if (strlen(token) != 32) return;
    if (strcmp(kind, "H") == 0) {
        register_client(address, token, session, value);
        return;
    }
    if (strcmp(session, server_token) != 0) return;
    int index = -1;
    for (int i = 0; i < MAX_CLIENTS; i++) if (same_peer(&clients[i], address, token)) { index = i; break; }
    if (index < 0) return;
    struct Connection *client = &clients[index];
    client->heard = now_ms();
    int number_value;
    if (strcmp(kind, "P") == 0) { reply(index, "P"); return; }
    if (strcmp(kind, "B") == 0) { disconnect_client(index); return; }
    if (!number(value, 1, 2147483647, &number_value)) return;
    if (strcmp(kind, "A") == 0 && client->queued && number_value == client->sequence) {
        client->first = (client->first + 1) % QUEUE_SIZE;
        client->queued--;
        client->sequence++;
        client->sent = 0;
    }
    if (!shutting_down && strcmp(kind, "C") == 0 && client->role == ROLE_PERSON &&
        pending[client->person] == number_value) acknowledged[client->person] = true;
}

static void network_step(void) {
    struct pollfd item = {listener, POLLIN, 0};
    if (poll(&item, 1, 20) < 0 && errno != EINTR) { failed = true; return; }
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i].active && now_ms() - clients[i].heard >= 4000) disconnect_client(i);
    }
    if (item.revents & POLLIN) {
        for (int count = 0; count < 128; count++) {
            char packet[PACKET_SIZE];
            struct sockaddr_in address;
            socklen_t size = sizeof(address);
            ssize_t received = recvfrom(listener, packet, sizeof(packet), MSG_TRUNC,
                (struct sockaddr *)&address, &size);
            if (received < 0) break;
            if (received == 0 || received >= (ssize_t)sizeof(packet) || memchr(packet, 0, (size_t)received)) continue;
            packet[received] = 0;
            receive_packet(packet, &address);
        }
    }
    for (int i = 0; i < MAX_CLIENTS; i++) {
        struct Connection *client = &clients[i];
        if (!client->active || !client->queued || now_ms() - client->sent < 250) continue;
        char packet[PACKET_SIZE];
        snprintf(packet, sizeof(packet), "D %s %s %d %s", client->token, server_token,
            client->sequence, client->output[client->first]);
        send_packet(listener, &client->address, packet);
        client->sent = now_ms();
    }
}

static bool connected(int person) {
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i].active && clients[i].role == ROLE_PERSON &&
            clients[i].person == person)
            return true;
    }
    return false;
}

static bool precedes(int candidate, int current) {
    if (current < 0) return true;
    struct Person* a = &model.persons[candidate];
    struct Person* b = &model.persons[current];
    if (model.priority && a->emergency != b->emergency) return a->emergency;
    if (a->arrival_ms != b->arrival_ms) return a->arrival_ms < b->arrival_ms;
    return a->id < b->id;
}

static void start_group(void) {
    int first = -1;
    int complete = 0;
    for (int i = 0; i < model.total; i++) {
        if (model.persons[i].request_state == REQUEST_DONE) complete++;
        if (model.persons[i].request_state == REQUEST_WAITING && connected(i) &&
            precedes(i, first))
            first = i;
    }
    if (complete == model.total) {
        finished = true;
        return;
    }
    if (first < 0) return;
    direction = model.persons[first].direction;
    int air_needed, energy_needed;
    if (!enough_resources(&model.chamber, direction, &air_needed,
                          &energy_needed)) {
        event(-1, "Insufficient resources: need air=%d energy=%d", air_needed,
              energy_needed);
        failed = true;
        return;
    }
    group_size = 0;
    int limit = 1;
    if (model.group_mode) limit = model.chamber.capacity;
    while (group_size < limit) {
        int selected = -1;
        for (int i = 0; i < model.total; i++) {
            struct Person* p = &model.persons[i];
            if (p->request_state == REQUEST_WAITING &&
                (int)p->direction == direction && connected(i) &&
                precedes(i, selected))
                selected = i;
        }
        if (selected < 0) break;
        group[group_size++] = selected;
        model.persons[selected].request_state = REQUEST_ACTIVE;
        event(selected, "Person %d selected for passage",
              model.persons[selected].id);
    }
    phase = PHASE_PREPARE;
    due = 0;
}

static bool device_action(int kind, int target) {
    struct Airlock* a = &model.chamber;
    if (kind == 2) return change_pressure(a, target);
    if (kind == 0) {
        if (target) return open_inner_door(a);
        return close_inner_door(a);
    }
    if (target) return open_outer_door(a);
    return close_outer_door(a);
}

static void movement(void) {
    bool all = true;
    for (int g = 0; g < group_size; g++) {
        int person = group[g];
        if (!pending[person]) {
            pending[person] = ++sequence;
            acknowledged[person] = false;
            for (int i = 0; i < MAX_CLIENTS; i++) {
                if (clients[i].active && clients[i].role == ROLE_PERSON &&
                    clients[i].person == person)
                    send_command(i, person);
            }
        }
        if (!acknowledged[person]) all = false;
    }
    if (!all) return;
    for (int g = 0; g < group_size; g++) {
        int person = group[g];
        struct Person* p = &model.persons[person];
        bool ok;
        if (phase == PHASE_BOARD) {
            if (direction == DIRECTION_TO_SPACE)
                ok = enter_from_station(&model.chamber, p);
            else
                ok = enter_from_space(&model.chamber, p);
        }
        else {
            if (direction == DIRECTION_TO_SPACE)
                ok = exit_to_space(&model.chamber, p);
            else
                ok = exit_to_station(&model.chamber, p);
        }
        if (!ok) {
            failed = true;
            return;
        }
        pending[person] = 0;
        event(person, "Person %d moved; location=%s inside=%d", p->id,
              location_name(p->location), model.chamber.people_inside);
    }
    phase++;
}

static void simulation_step(void) {
    for (int i = 0; i < model.total; i++) {
        struct Person* p = &model.persons[i];
        if (p->request_state == REQUEST_NOT_ARRIVED && connected(i) &&
            now_ms() - began >= p->arrival_ms) {
            p->request_state = REQUEST_WAITING;
            event(i, "Person %d requested %s emergency=%d", p->id,
                  direction_name(p->direction), p->emergency);
        }
    }
    if (phase == PHASE_IDLE) {
        start_group();
        return;
    }
    if (phase == PHASE_BOARD || phase == PHASE_EXIT) {
        movement();
        return;
    }
    if (phase == PHASE_COMPLETE) {
        for (int g = 0; g < group_size; g++) {
            int person = group[g];
            model.persons[person].request_state = REQUEST_DONE;
            event(person, "Person %d completed passage",
                  model.persons[person].id);
            for (int i = 0; i < MAX_CLIENTS; i++) {
                if (clients[i].role == ROLE_PERSON &&
                    clients[i].person == person)
                    queue_line(i, "DONE\n");
            }
        }
        phase = PHASE_IDLE;
        return;
    }
    int entry_door = 0, exit_door = 1;
    int entry_pressure = PRESSURE_NORMAL, exit_pressure = PRESSURE_LOW;
    if (direction == DIRECTION_TO_STATION) {
        entry_door = 1;
        exit_door = 0;
        entry_pressure = PRESSURE_LOW;
        exit_pressure = PRESSURE_NORMAL;
    }
    int kind = 2, target = entry_pressure;
    if (phase == PHASE_OPEN_ENTRY) {
        kind = entry_door;
        target = 1;
    }
    if (phase == PHASE_CLOSE_ENTRY) {
        kind = entry_door;
        target = 0;
    }
    if (phase == PHASE_CHANGE_PRESSURE) target = exit_pressure;
    if (phase == PHASE_OPEN_EXIT) {
        kind = exit_door;
        target = 1;
    }
    if (phase == PHASE_CLOSE_EXIT) {
        kind = exit_door;
        target = 0;
    }
    int current = model.chamber.pressure.value;
    if (kind == 0) current = model.chamber.inner.open;
    if (kind == 1) current = model.chamber.outer.open;
    if (current == target) {
        phase++;
        return;
    }
    if (!due) {
        int duration = model.chamber.inner.duration;
        if (kind == 2) duration = model.chamber.pressure.duration;
        due = now_ms() + duration;
        event(-1, "%s started; target=%d", device_name(kind), target);
        return;
    }
    if (now_ms() < due) return;
    due = 0;
    if (rand() % 100 < model.failure_rate || !device_action(kind, target)) {
        event(-1, "%s failed", device_name(kind));
        failed = true;
        return;
    }
    event(-1, "%s completed; target=%d air=%d energy=%d", device_name(kind),
          target, model.chamber.air, model.chamber.energy);
    phase++;
}

int main(int argc, char** argv) {
    if (argc != 5) {
        fprintf(stderr, "Usage: %s IP PORT input.txt new.log\n", argv[0]);
        return 1;
    }
    setup_signals();
    if (!read_input(argv[3])) {
        fprintf(stderr, "Invalid input\n");
        return 1;
    }
    model.chamber.pressure.value = PRESSURE_NORMAL;
    listener = open_socket(argv[1], argv[2], true);
    if (listener < 0) {
        perror("Listen");
        return 1;
    }
    log_fd = open(argv[4], O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (log_fd < 0) {
        perror("Log");
        close(listener);
        return 1;
    }
    if (!make_token(server_token)) { perror("Session token"); close(log_fd); close(listener); return 1; }
    srand(model.random_seed);
    began = now_ms();
    printf("Listening on %s:%s\n", argv[1], argv[2]);
    fflush(stdout);
    while (!stopped && !finished && !failed) {
        network_step();
        if (stopped) break;
        simulation_step();
        if (!is_airlock_safe(model.chamber)) failed = true;
    }
    shutting_down = true;
    bool closed = close_inner_door(&model.chamber);
    closed = close_outer_door(&model.chamber) && closed;
    if (!closed) failed = true;
    int completed = 0;
    for (int i = 0; i < model.total; i++) {
        if (model.persons[i].request_state == REQUEST_ACTIVE)
            model.persons[i].request_state = REQUEST_INTERRUPTED;
        if (model.persons[i].request_state == REQUEST_DONE) completed++;
        event(i, "Person %d final: location=%s status=%s", model.persons[i].id,
              location_name(model.persons[i].location),
              status_name(model.persons[i].request_state));
    }
    event(-1,
          "Final: completed=%d/%d stopped=%d failed=%d safe=%d inside=%d "
          "doors=%d,%d",
          completed, model.total, stopped != 0, failed,
          is_airlock_safe(model.chamber), model.chamber.people_inside,
          model.chamber.inner.open, model.chamber.outer.open);
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (!clients[i].active) continue;
        if (clients[i].role == ROLE_OBSERVER) snapshot(i);
        queue_line(i, "STOP\n");
    }
    long long deadline = now_ms() + 15000;
    while (now_ms() < deadline) {
        bool queued = false;
        for (int i = 0; i < MAX_CLIENTS; i++)
            if (clients[i].active && clients[i].queued) queued = true;
        if (!queued) break;
        network_step();
    }
    for (int i = 0; i < MAX_CLIENTS; i++)
        if (clients[i].active) disconnect_client(i);
    close(listener);
    close(log_fd);
    return failed || stopped ? 1 : 0;
}

