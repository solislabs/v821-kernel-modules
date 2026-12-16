/*
 * Lightweight RFC2217 (Telnet Com Port Control) TCP <-> Serial Bridge for Allwinner V821
 * Supports pyserial / esptool.py (rfc2217://192.168.5.1:3333) with full DTR/RTS auto-reset.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <termios.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>

#define DEFAULT_PORT 3333

/* Telnet bytes */
#define TN_IAC  255
#define TN_DONT 254
#define TN_DO   253
#define TN_WONT 252
#define TN_WILL 251
#define TN_SB   250
#define TN_SE   240

#define OPT_BINARY      0
#define OPT_SUPPRESS_GA 3
#define OPT_COM_PORT    44

/* RFC2217 Client -> Server commands */
#define CMD_SET_BAUDRATE 1
#define CMD_SET_DATASIZE 2
#define CMD_SET_PARITY   3
#define CMD_SET_STOPSIZE 4
#define CMD_SET_CONTROL  5
#define CMD_PURGE_DATA   12

static speed_t baud_to_speed(uint32_t baud) {
    switch (baud) {
        case 9600:    return B9600;
        case 19200:   return B19200;
        case 38400:   return B38400;
        case 57600:   return B57600;
        case 115200:  return B115200;
        case 230400:  return B230400;
        case 460800:  return B460800;
        case 921600:  return B921600;
        case 1000000: return B1000000;
        case 1500000: return B1500000;
        case 2000000: return B2000000;
        default:      return B115200;
    }
}

static int open_serial(const char *preferred) {
    const char *candidates[] = { preferred, "/dev/ttyACM0", "/dev/ttyUSB0", "/dev/ttyACM1", "/dev/ttyUSB1" };
    int fd = -1;
    const char *chosen = NULL;
    for (int i = 0; i < 5; i++) {
        if (!candidates[i] || !candidates[i][0]) continue;
        fd = open(candidates[i], O_RDWR | O_NOCTTY | O_NONBLOCK);
        if (fd >= 0) {
            chosen = candidates[i];
            break;
        }
    }
    if (fd < 0) return -1;

    struct termios tty;
    if (tcgetattr(fd, &tty) == 0) {
        cfmakeraw(&tty);
        cfsetispeed(&tty, B115200);
        cfsetospeed(&tty, B115200);
        tty.c_cflag |= (CLOCAL | CREAD | CS8);
        tty.c_cflag &= ~(PARENB | CSTOPB | CRTSCTS);
        tty.c_cc[VMIN] = 0;
        tty.c_cc[VTIME] = 0;
        tcsetattr(fd, TCSANOW, &tty);
    }
    printf("[RFC2217] Opened serial device: %s\n", chosen);
    fflush(stdout);
    return fd;
}

static void send_telnet_cmd(int sock, uint8_t verb, uint8_t opt) {
    uint8_t b[3] = { TN_IAC, verb, opt };
    send(sock, b, 3, 0);
}

static void send_subneg_reply(int sock, uint8_t cmd, const uint8_t *payload, int len) {
    uint8_t buf[64];
    int idx = 0;
    buf[idx++] = TN_IAC;
    buf[idx++] = TN_SB;
    buf[idx++] = OPT_COM_PORT;
    buf[idx++] = cmd + 100; /* Server -> Client response code is cmd + 100 */
    for (int i = 0; i < len && idx < 60; i++) {
        if (payload[i] == TN_IAC) buf[idx++] = TN_IAC;
        buf[idx++] = payload[i];
    }
    buf[idx++] = TN_IAC;
    buf[idx++] = TN_SE;
    send(sock, buf, idx, 0);
}

static void handle_com_port_cmd(int sock, int ser_fd, const uint8_t *data, int len, uint32_t *cur_baud) {
    if (len < 1) return;
    uint8_t cmd = data[0];
    if (cmd == CMD_SET_BAUDRATE && len >= 5) {
        uint32_t baud = ((uint32_t)data[1] << 24) | ((uint32_t)data[2] << 16) |
                        ((uint32_t)data[3] << 8)  | (uint32_t)data[4];
        if (baud > 0) {
            *cur_baud = baud;
            if (ser_fd >= 0) {
                struct termios tty;
                if (tcgetattr(ser_fd, &tty) == 0) {
                    speed_t sp = baud_to_speed(baud);
                    cfsetispeed(&tty, sp);
                    cfsetospeed(&tty, sp);
                    tcsetattr(ser_fd, TCSANOW, &tty);
                }
            }
        }
        uint8_t rep[4] = {
            (uint8_t)((*cur_baud >> 24) & 0xFF),
            (uint8_t)((*cur_baud >> 16) & 0xFF),
            (uint8_t)((*cur_baud >> 8) & 0xFF),
            (uint8_t)(*cur_baud & 0xFF)
        };
        send_subneg_reply(sock, CMD_SET_BAUDRATE, rep, 4);
    } else if (cmd == CMD_SET_DATASIZE && len >= 2) {
        uint8_t rep = data[1] ? data[1] : 8;
        send_subneg_reply(sock, CMD_SET_DATASIZE, &rep, 1);
    } else if (cmd == CMD_SET_PARITY && len >= 2) {
        uint8_t rep = data[1] ? data[1] : 1; /* 1 = NONE */
        send_subneg_reply(sock, CMD_SET_PARITY, &rep, 1);
    } else if (cmd == CMD_SET_STOPSIZE && len >= 2) {
        uint8_t rep = data[1] ? data[1] : 1; /* 1 = 1 stop bit */
        send_subneg_reply(sock, CMD_SET_STOPSIZE, &rep, 1);
    } else if (cmd == CMD_SET_CONTROL && len >= 2) {
        uint8_t val = data[1];
        if (ser_fd >= 0) {
            int bits = 0;
            if (val == 8) { /* DTR ON */
                bits = TIOCM_DTR;
                ioctl(ser_fd, TIOCMBIS, &bits);
            } else if (val == 9) { /* DTR OFF */
                bits = TIOCM_DTR;
                ioctl(ser_fd, TIOCMBIC, &bits);
            } else if (val == 11) { /* RTS ON */
                bits = TIOCM_RTS;
                ioctl(ser_fd, TIOCMBIS, &bits);
            } else if (val == 12) { /* RTS OFF */
                bits = TIOCM_RTS;
                ioctl(ser_fd, TIOCMBIC, &bits);
            }
        }
        send_subneg_reply(sock, CMD_SET_CONTROL, &val, 1);
    } else if (cmd == CMD_PURGE_DATA && len >= 2) {
        uint8_t val = data[1];
        if (ser_fd >= 0) {
            if (val == 1) tcflush(ser_fd, TCIFLUSH);
            else if (val == 2) tcflush(ser_fd, TCOFLUSH);
            else tcflush(ser_fd, TCIOFLUSH);
        }
        send_subneg_reply(sock, CMD_PURGE_DATA, &val, 1);
    } else if (len >= 2) {
        send_subneg_reply(sock, cmd, data + 1, len - 1);
    }
}

static void bridge_client(int sock, const char *dev_path) {
    int nodelay = 1;
    setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));

    int ser_fd = open_serial(dev_path);
    if (ser_fd < 0) {
        printf("[RFC2217] No serial device found!\n");
        fflush(stdout);
        close(sock);
        return;
    }

    /* Negotiate Telnet binary + suppress-GA + COM-PORT-OPTION */
    send_telnet_cmd(sock, TN_WILL, OPT_BINARY);
    send_telnet_cmd(sock, TN_DO, OPT_BINARY);
    send_telnet_cmd(sock, TN_WILL, OPT_SUPPRESS_GA);
    send_telnet_cmd(sock, TN_DO, OPT_SUPPRESS_GA);
    send_telnet_cmd(sock, TN_WILL, OPT_COM_PORT);
    send_telnet_cmd(sock, TN_DO, OPT_COM_PORT);

    uint32_t cur_baud = 115200;
    enum { ST_DATA, ST_IAC, ST_OPT, ST_SB, ST_SB_IAC } state = ST_DATA;
    uint8_t iac_verb = 0;
    uint8_t sb_buf[64];
    int sb_len = 0;

    uint8_t tcp_in[2048];
    uint8_t ser_in[2048];
    uint8_t tcp_out[4096];
    uint8_t ser_out[2048];

    while (1) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(sock, &rfds);
        int maxfd = sock;
        if (ser_fd >= 0) {
            FD_SET(ser_fd, &rfds);
            if (ser_fd > maxfd) maxfd = ser_fd;
        }

        struct timeval tv = { .tv_sec = 0, .tv_usec = 100000 };
        int r = select(maxfd + 1, &rfds, NULL, NULL, &tv);
        if (r < 0) {
            if (errno == EINTR) continue;
            break;
        }

        if (ser_fd < 0) {
            ser_fd = open_serial(dev_path);
        }

        if (FD_ISSET(sock, &rfds)) {
            ssize_t n = recv(sock, tcp_in, sizeof(tcp_in), 0);
            if (n <= 0) break;

            int sout_len = 0;
            for (ssize_t i = 0; i < n; i++) {
                uint8_t b = tcp_in[i];
                switch (state) {
                    case ST_DATA:
                        if (b == TN_IAC) {
                            state = ST_IAC;
                        } else {
                            ser_out[sout_len++] = b;
                        }
                        break;
                    case ST_IAC:
                        if (b == TN_IAC) {
                            ser_out[sout_len++] = TN_IAC;
                            state = ST_DATA;
                        } else if (b == TN_SB) {
                            sb_len = 0;
                            state = ST_SB;
                        } else if (b == TN_WILL || b == TN_WONT || b == TN_DO || b == TN_DONT) {
                            iac_verb = b;
                            state = ST_OPT;
                        } else {
                            state = ST_DATA;
                        }
                        break;
                    case ST_OPT:
                        /* Ignore / accept basic options without echoing loops */
                        (void)iac_verb;
                        state = ST_DATA;
                        break;
                    case ST_SB:
                        if (b == TN_IAC) {
                            state = ST_SB_IAC;
                        } else if (sb_len < (int)sizeof(sb_buf)) {
                            sb_buf[sb_len++] = b;
                        }
                        break;
                    case ST_SB_IAC:
                        if (b == TN_SE) {
                            if (sb_len >= 2 && sb_buf[0] == OPT_COM_PORT) {
                                handle_com_port_cmd(sock, ser_fd, sb_buf + 1, sb_len - 1, &cur_baud);
                            }
                            state = ST_DATA;
                        } else if (b == TN_IAC) {
                            if (sb_len < (int)sizeof(sb_buf)) sb_buf[sb_len++] = TN_IAC;
                            state = ST_SB;
                        } else {
                            state = ST_DATA;
                        }
                        break;
                }
            }
            if (sout_len > 0 && ser_fd >= 0) {
                int off = 0;
                while (off < sout_len) {
                    ssize_t w = write(ser_fd, ser_out + off, sout_len - off);
                    if (w > 0) off += w;
                    else if (errno == EAGAIN || errno == EWOULDBLOCK) usleep(500);
                    else { close(ser_fd); ser_fd = -1; break; }
                }
            }
        }

        if (ser_fd >= 0 && FD_ISSET(ser_fd, &rfds)) {
            ssize_t n = read(ser_fd, ser_in, sizeof(ser_in));
            if (n > 0) {
                int tout_len = 0;
                for (ssize_t i = 0; i < n; i++) {
                    if (ser_in[i] == TN_IAC) tcp_out[tout_len++] = TN_IAC;
                    tcp_out[tout_len++] = ser_in[i];
                }
                int off = 0;
                while (off < tout_len) {
                    ssize_t w = send(sock, tcp_out + off, tout_len - off, 0);
                    if (w > 0) off += w;
                    else break;
                }
            } else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
                close(ser_fd);
                ser_fd = -1;
            }
        }
    }

    if (ser_fd >= 0) close(ser_fd);
    close(sock);
}

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);
    int port = (argc > 1) ? atoi(argv[1]) : DEFAULT_PORT;
    const char *dev = (argc > 2) ? argv[2] : "";

    int srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) return 1;
    int opt = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(port);

    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind");
        return 1;
    }
    listen(srv, 2);
    printf("[RFC2217] Listening on 0.0.0.0:%d\n", port);
    fflush(stdout);

    while (1) {
        int client = accept(srv, NULL, NULL);
        if (client >= 0) {
            printf("[RFC2217] Client connected\n");
            fflush(stdout);
            bridge_client(client, dev);
            printf("[RFC2217] Client disconnected\n");
            fflush(stdout);
        }
    }
    return 0;
}
