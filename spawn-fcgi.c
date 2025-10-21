#include <sys/types.h>      // 系统类型定义
#include <sys/time.h>       // 时间相关
#include <sys/stat.h>       // 文件状态
#include <stdlib.h>         // 标准库（如 malloc, atoi）
#include <string.h>         // 字符串操作
#include <errno.h>          // 错误码
#include <stdio.h>          // 输入输出
#include <unistd.h>         // Unix 兼容（如 close）
#include <fcntl.h>          // 文件控制
#include <getopt.h>         // 命令行参数解析
#include <ws2tcpip.h>       // Winsock TCP/IP
#include <winsock2.h>       // Windows Socket 2
#include <windows.h>        // Windows API
#include <io.h>             // 输入输出（用于 _open_osfhandle）
#include <share.h>          // 共享文件

#define FCGI_LISTENSOCK_FILENO 0  // FastCGI 监听套接字在 stdin (FD 0)

// Unix 路径长度（Windows 不常用，但保留）
#define UNIX_PATH_LEN 108

typedef unsigned short int sa_family_t;  // 地址族类型

// Unix 域套接字结构（Windows 支持有限）
struct sockaddr_un {
    sa_family_t sun_family;
    char sun_path[UNIX_PATH_LEN];
};

// 计算 sockaddr_un 长度
#define SUN_LEN(p) ((size_t)(((struct sockaddr_un *) NULL)->sun_path) + strlen((p)->sun_path))

// 核心函数：启动 FastCGI 连接和进程
int fcgi_spawn_connection(char *appPath, char **appArgv, char *addr, unsigned short port, const char *unixsocket, int fork_count, int child_count, int pid_fd, int nofork) {
    SOCKET fcgi_fd;  // 套接字描述符
    int socket_type, rc = 0;  // 套接字类型，返回码

    struct sockaddr_un fcgi_addr_un;  // Unix 地址
    struct sockaddr_in fcgi_addr_in; // IPv4 地址
    struct sockaddr *fcgi_addr;      // 通用地址指针

    socklen_t servlen;  // 地址长度

    WORD wVersion = MAKEWORD(2, 0);  // Winsock 版本 2.0
    WSADATA wsaData;  // Winsock 数据

    // 限制 child_count（子进程数，默认 5，范围 2-256）
    if (child_count < 2) child_count = 5;
    if (child_count > 256) child_count = 256;

    // 如果指定 Unix socket，Windows 支持有限，打印警告并返回错误
    if (unixsocket) {
        fprintf(stderr, "警告：Windows 上 Unix socket 支持有限，请使用 TCP 模式。\n");
        return -1;
    } else {
        // TCP 模式：设置 IPv4 地址
        fcgi_addr_in.sin_family = AF_INET;
        if (addr != NULL) {
            fcgi_addr_in.sin_addr.s_addr = inet_addr(addr);  // 绑定指定 IP
        } else {
            fcgi_addr_in.sin_addr.s_addr = htonl(INADDR_ANY);  // 绑定所有接口
        }
        fcgi_addr_in.sin_port = htons(port);  // 绑定端口
        servlen = sizeof(fcgi_addr_in);
        socket_type = AF_INET;
        fcgi_addr = (struct sockaddr *) &fcgi_addr_in;
    }

    // 初始化 Winsock
    if (WSAStartup(wVersion, &wsaData)) {
        fprintf(stderr, "WSAStartup 失败：错误码 %d\n", WSAGetLastError());
        return -1;
    }

    // 创建套接字
    if ((fcgi_fd = socket(socket_type, SOCK_STREAM, 0)) == INVALID_SOCKET) {
        fprintf(stderr, "socket 创建失败：错误码 %d\n", WSAGetLastError());
        WSACleanup();  // 清理 Winsock
        return -1;
    }

    // 尝试连接：如果已存在服务器，失败并返回（不启动）
    if (connect(fcgi_fd, fcgi_addr, servlen) == 0) {
        fprintf(stderr, "套接字已被占用，无法启动新进程。\n");
        closesocket(fcgi_fd);
        WSACleanup();
        return -1;
    }

    // 连接失败（正常，说明端口空闲），关闭并重新创建监听套接字
    closesocket(fcgi_fd);
    if ((fcgi_fd = socket(socket_type, SOCK_STREAM, 0)) == INVALID_SOCKET) {
        fprintf(stderr, "socket 重新创建失败：错误码 %d\n", WSAGetLastError());
        WSACleanup();
        return -1;
    }

    // 允许重用地址（避免 TIME_WAIT 问题）
    int val = 1;
    if (setsockopt(fcgi_fd, SOL_SOCKET, SO_REUSEADDR, (char*)&val, sizeof(val)) < 0) {
        fprintf(stderr, "setsockopt 失败：错误码 %d\n", WSAGetLastError());
        closesocket(fcgi_fd);
        WSACleanup();
        return -1;
    }

    // 绑定地址
    if (bind(fcgi_fd, fcgi_addr, servlen) < 0) {
        fprintf(stderr, "bind 失败：错误码 %d\n", WSAGetLastError());
        closesocket(fcgi_fd);
        WSACleanup();
        return -1;
    }

    // 监听连接（队列最大）
    if (listen(fcgi_fd, SOMAXCONN) < 0) {
        fprintf(stderr, "listen 失败：错误码 %d\n", WSAGetLastError());
        closesocket(fcgi_fd);
        WSACleanup();
        return -1;
    }

    // 构建命令行字符串（appPath + 参数）
    char cmdline[2048] = {0};
    if (appPath) {
        strcpy(cmdline, appPath);
        if (appArgv) {
            for (int i = 1; appArgv[i]; i++) {
                strcat(cmdline, " ");
                strcat(cmdline, appArgv[i]);  // 添加 app 参数
            }
        }
    }

    // 循环启动 fork_count 个进程
    while (fork_count-- > 0) {
        PROCESS_INFORMATION pi;  // 进程信息
        STARTUPINFO si = {0};    // 启动信息
        si.cb = sizeof(STARTUPINFO);
        si.dwFlags = STARTF_USESTDHANDLES;

        // 关键：将 socket 转为文件句柄，并设为二进制模式（MapServer FCGI 需要）
        intptr_t stdin_handle = _open_osfhandle((intptr_t)fcgi_fd, _O_BINARY | _O_APPEND);
        if (stdin_handle == -1) {
            fprintf(stderr, "stdin 句柄创建失败：错误码 %d\n", errno);
            continue;
        }
        si.hStdInput = (HANDLE)_get_osfhandle((int)stdin_handle);
        si.hStdOutput = INVALID_HANDLE_VALUE;  // 无输出
        si.hStdError = INVALID_HANDLE_VALUE;   // 无错误输出

        // 创建进程（隐藏窗口，继承 stdin）
        if (!CreateProcess(NULL, cmdline, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
            fprintf(stderr, "CreateProcess 失败：错误码 %lu\n", GetLastError());
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            continue;
        }

        // 成功：打印 PID
        fprintf(stdout, "子进程启动成功：PID %lu\n", pi.dwProcessId);

        // 写入 PID 到文件（多 PID 一行一个）
        if (pid_fd != -1) {
            char pid_str[32];
            sprintf(pid_str, "%lu\n", pi.dwProcessId);
            lseek(pid_fd, 0, SEEK_END);  // 追加
            write(pid_fd, pid_str, strlen(pid_str));
        }

        // 关闭句柄
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }

    // 清理
    closesocket(fcgi_fd);
    WSACleanup();
    return rc;
}

// 显示版本
void show_version() {
    printf("spawn-fcgi-win32 - Windows 版 FastCGI 进程启动器\n");
}

// 显示帮助
void show_help() {
    printf(
        "用法: spawn-fcgi [选项] -- <fcgiapp> [fcgi app 参数]\n"
        "\n"
        "选项:\n"
        " -f <fcgiapp>  fcgi 应用文件名\n"
        " -a <addr>     绑定 IP 地址（默认所有接口）\n"
        " -p <port>     绑定 TCP 端口\n"
        " -C <childs>   每个进程子进程数（默认 5）\n"
        " -F <forks>    启动进程数（默认 1）\n"
        " -P <path>     PID 文件路径\n"
        " -n            不 fork（调试用）\n"
        " -v            显示版本\n"
        " -h            显示此帮助\n"
        "\n"
        "示例: spawn-fcgi.exe -f mapserv.exe -p 9999 -a 127.0.0.1 -F 5\n"
    );
}

// 主函数：解析参数并调用核心函数
int main(int argc, char **argv) {
    char *fcgi_app = NULL, *unixsocket = NULL, *pid_file = NULL, *addr = NULL;
    char **fcgi_app_argv = NULL;  // app 参数数组
    unsigned short port = 0;
    int child_count = 5;
    int fork_count = 1;
    int pid_fd = -1;
    int nofork = 0;
    int o;

    // 解析命令行选项
    while ((o = getopt(argc, argv, "f:a:p:C:F:s:P:nvh")) != -1) {
        switch (o) {
        case 'f': fcgi_app = optarg; break;  // 应用路径
        case 'a': addr = optarg; break;      // IP
        case 'p': port = (unsigned short)strtol(optarg, NULL, 10); break;  // 端口
        case 'C': child_count = strtol(optarg, NULL, 10); break;  // 子进程数
        case 'F': fork_count = strtol(optarg, NULL, 10); break;   // 进程数
        case 's': unixsocket = optarg; break;  // Unix socket（忽略）
        case 'P': pid_file = optarg; break;    // PID 文件
        case 'n': nofork = 1; break;           // 不 fork
        case 'v': show_version(); return 0;
        case 'h': show_help(); return 0;
        default: show_help(); return -1;
        }
    }

    // 处理 -- <app> 模式（如果有额外参数）
    if (optind < argc) {
        fcgi_app_argv = &argv[optind];
        if (!fcgi_app) fcgi_app = fcgi_app_argv[0];  // 用第一个作为 appPath
    }

    // 检查必需参数
    if (!fcgi_app || port == 0) {
        fprintf(stderr, "错误：必须指定应用 (-f) 和端口 (-p)。\n");
        show_help();
        return -1;
    }

    if (unixsocket && port) {
        fprintf(stderr, "错误：不能同时用 Unix socket 和 TCP 端口。\n");
        return -1;
    }

    // 处理 PID 文件：创建或打开
    if (pid_file) {
        pid_fd = open(pid_file, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (pid_fd == -1) {
            fprintf(stderr, "PID 文件打开失败：%s\n", strerror(errno));
            return -1;
        }
    }

    // 调用核心函数
    return fcgi_spawn_connection(fcgi_app, fcgi_app_argv, addr, port, unixsocket, fork_count, child_count, pid_fd, nofork);
}