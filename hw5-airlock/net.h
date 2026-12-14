#ifndef NET_H
#define NET_H
#include <stdbool.h>
#include <signal.h>
#include <netinet/in.h>
#define PACKET_SIZE 1400
extern volatile sig_atomic_t stopped;
void setup_signals(void);
long long now_ms(void);
bool number(const char *text, int minimum, int maximum, int *value);
bool make_token(char token[33]);
bool parse_address(const char *ip, const char *port, struct sockaddr_in *address);
int open_socket(const char *ip, const char *port, bool server);
bool send_packet(int fd, const struct sockaddr_in *address, const char *packet);
#endif
