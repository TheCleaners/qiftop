/*
 * One short-lived process with one connection, for measure.py.
 *   short-client tcp|udp|sendto <ipv4> <port> <hold_ms>
 * Exchanges one byte, holds the socket for hold_ms, prints "pid local_port".
 */
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <arpa/inet.h>
#include <netinet/in.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    if (argc != 5)
        return 2;
    const int tcp = strcmp(argv[1], "tcp") == 0;
    struct sockaddr_in peer, self;
    socklen_t len = sizeof(self);
    struct timeval tv = {5, 0};
    char c = 'x';

    memset(&peer, 0, sizeof(peer));
    peer.sin_family = AF_INET;
    peer.sin_port = htons((unsigned short)atoi(argv[3]));
    if (inet_pton(AF_INET, argv[2], &peer.sin_addr) != 1)
        return 2;

    const int s = socket(AF_INET, tcp ? SOCK_STREAM : SOCK_DGRAM, 0);
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    if (strcmp(argv[1], "sendto") == 0) {
        if (sendto(s, &c, 1, 0, (struct sockaddr *)&peer, sizeof(peer)) != 1)
            return 1;
    } else if (connect(s, (struct sockaddr *)&peer, sizeof(peer)) != 0
               || send(s, &c, 1, 0) != 1) {
        return 1;
    }
    if (recv(s, &c, 1, 0) != 1 || getsockname(s, (struct sockaddr *)&self, &len) != 0)
        return 1;
    usleep((useconds_t)atoi(argv[4]) * 1000);
    printf("%d %d\n", (int)getpid(), ntohs(self.sin_port));
    return 0;
}
