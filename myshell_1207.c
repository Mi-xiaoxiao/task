// 12.7,初步实现shell的几个基本功能

#define _POSIX_C_SOURCE 200809L

#include <stdio.h>      // printf, getline, perror
#include <stdlib.h>     // free
#include <string.h>     // strcspn, strtok, strcmp
#include <unistd.h>     // fork, execvp, _exit, getpid
#include <sys/wait.h>   // waitpid

int main(void) {
    char  *line=NULL;  // getline 自动扩容的缓冲区 
    size_t cap=0;

    while (1) {
        printf("myshell$ ");
        fflush(stdout);  // 必须刷新，否则提示符可能憋在缓冲区里不显示 

        // 1. 读取一行 
        ssize_t n = getline(&line, &cap, stdin); // ssize_t = signed + size_t,32位机上表示int，64位机上是long long

        if (n == -1) break; // 读到 EOF（Ctrl+D）或出错，退出循环 

        // 剥去行尾换行符 
        line[strcspn(line, "\n")] = '\0';

        // 2. 切分为参数数组（阶段1先用最简单粗暴的 strtok） 
        char *argv[64];
        int argc = 0;
        char *tok = strtok(line, " \t");
        while (tok && argc < 63) {
            argv[argc++] = tok;
            tok = strtok(NULL, " \t");
        }
        argv[argc] = NULL; // execvp 靠这个 NULL 知道参数结束 

        if (argc == 0) continue; // 用户只敲了回车，重新循环 

        if (strcmp(argv[0], "exit") == 0) break;

        // 3. 多进程执行 
        pid_t pid = fork();
        if (pid == 0) {

            execvp(argv[0], argv); // 子进程：装载新程序，覆盖掉当前的 myshell 代码 
            
            // 如果走到这里，说明 execvp 失败（比如命令拼错了） 
            perror("execvp");
            _exit(127); // 注意：必须用 _exit，不能用 exit 
        } else if (pid > 0) {
            // 父进程：挂起等待子进程结束，并回收它防止变成僵尸 
            int status;
            waitpid(pid, &status, 0);
        } else {
            perror("fork"); // fork 失败（极少见，比如系统资源耗尽） */
        }
    }

    free(line);
    return 0;
}

