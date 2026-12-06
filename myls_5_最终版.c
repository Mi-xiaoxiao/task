// 12.4 基本实现完全ls的功能（第五个完整版）
#define _XOPEN_SOURCE 700 // 调整默认环境，使某些函数（如lstat）可以正常调用
#include <stdio.h>
#include <dirent.h> // DIR类型
#include <string.h>
#include <stdlib.h>
#include <unistd.h>   //getopt
#include <sys/stat.h> // stat ，权限转化中使用的宏定义
#include <pwd.h>      // 查询属主名：struct passwd及getpwuid
#include <grp.h>      // 查询属组名，其余同上
#include <time.h>
#include <sys/ioctl.h> // 判断屏幕终端ioctl
#include <locale.h>
#include <wchar.h> // mbstate_t结构体，汉字宽度

int show_all = 0;
int show_long = 0;
int show_inode = 0;
int show_blocks = 0;
int show_time = 0;
int show_r = 0;
int show_R = 0;
int show_k = 0; // 自定义：显示完整时间格式

char g_current_path[4096] = ".";

// 实现动态内存分布，定义结构体
typedef struct filelist
{
    char **names;
    unsigned int len;
    unsigned int cap;
} filelist;

int init(filelist *a);
int cmpname(const void *a, const void *b);
int cmptime(const void *a, const void *b);
char *turn_power(unsigned int a);
int add(filelist *a, unsigned int extra);
int push(filelist *a, const char *name);
char *getcolor(mode_t mode);
void do_ls(const char *path);
void print_grid(filelist *list, const char *path);
int get_display_width(const char *str);

// 主函数入口
int main(int argc, char *argv[])
{

    setlocale(LC_ALL, ""); // 在无任何参数时，作用于关于非ASCLL的中字符（如汉字）的终端对齐

    int opt; // 记录解析参数的临时变量
    while ((opt = getopt(argc, argv, "alistrRk")) != -1)
    {   // 解析参数

        // 依据读入的参数打开各项命令的开关

        if (opt == 'a')
        {   // 显示隐藏文件
            show_all = 1;
        }
        if (opt == 'l')
        {   // 显示详细信息
            show_long = 1;
        }
        if (opt == 'i')
        {   // 显示文件编号
            show_inode = 1;
        }
        if (opt == 's')
        {   // 显示磁盘空间
            show_blocks = 1;
        }
        if (opt == 't')
        {   // 按时间排序
            show_time = 1;
        }
        if (opt == 'r')
        {   // 反转当下顺序
            show_r = 1;
        }
        if (opt == 'R')
        {   // 遍历文件夹中的文件
            show_R = 1;
        }
        if (opt == 'k')
        {   // 显示完整时间
            show_k = 1;
        }
    }

    if (show_long == 0 && show_k == 1)
    {
        show_k = 0;
    }

    // 核心函数，读取文件
    // 支持外部路径参数（多路径遍历）
    if (optind < argc)
    {
        int sumpaths = argc - optind; // 计算总共有几个路径参数

        for (int i = optind; i < argc; i++)
        {
            // 如果用户传了多个路径会打印 目录名: 作为抬头
            if (sumpaths > 1)
            {
                if (i > optind)
                {
                    printf("\n"); // 目录之间空一行
                }
                printf("%s:\n", argv[i]); // 打印 /home:
            }
            do_ls(argv[i]); // 依次处理每一个路径
        }
    }
    else
    {
        do_ls("."); // 没有路径参数，默认处理当前目录
    }

    return 0;
}

// 以字典序排列
int cmpname(const void *a, const void *b)
{
    return strcmp(*(const char **)a, *(const char **)b);
}

// 以最近修改序排列
int cmptime(const void *a, const void *b)
{
    struct stat x, y;
    char path_a[5000], path_b[5000];

    // 把全局路径和文件名拼起来
    snprintf(path_a, sizeof(path_a), "%s/%s", g_current_path, *(const char **)a);
    snprintf(path_b, sizeof(path_b), "%s/%s", g_current_path, *(const char **)b);

    lstat(path_a, &x);
    lstat(path_b, &y);

    if (x.st_mtime == y.st_mtime)
    {
        return strcmp(*(const char **)a, *(const char **)b);
    }
    // 降序：新的在前
    return y.st_mtime - x.st_mtime;
}

// 权限（6位八进制数）的转化
char *turn_power(unsigned int a)
{
    static char s[11]; // 11个空间：文件类型+属人、属组、访客权限+‘\0’
    s[10] = '\0';

    if (S_ISDIR(a))
    {   // S_ISDIR是c语言定义好的宏定义，可以判断当前文件是否为文件夹
        s[0] = 'd';
    }
    else if (S_ISLNK(a))
    {   // 同上，判断是否为软连接
        s[0] = 'l';
    }
    else if (S_ISREG(a))
    {
        s[0] = '-'; // 普通文件
    }
    else if (S_ISCHR(a))
    {
        s[0] = 'c'; // 字符设备（如 /dev/tty、/dev/null）
    }
    else if (S_ISBLK(a))
    {
        s[0] = 'b'; // 块设备（如 /dev/sda、/dev/nvme0n1）
    }
    else if (S_ISFIFO(a))
    {
        s[0] = 'p'; // 命名管道（FIFO）
    }
    else if (S_ISSOCK(a))
    {
        s[0] = 's'; // 套接字文件
    }
    else
    {
        s[0] = '?'; // 未知类型，保留兜底
    }


    for (int i = 0; i < 3; i++)
    {
        int sign = (a >> (6 - i * 3)) & 7;

        /*
            位运算解析
           1.a>>(6-i*3)：
              通过右移操作，将目标权限组移动到最低位。
              i=0 时右移 6 位（处理 U）；i=1 时右移 3 位（处理 G）；i=2 时右移 0 位（处理 O）。

           2. & 7 (即按位与 0000 0111) ：
              7 的二进制是 0111，无论右移后前面有多少垃圾数据，只要 `& 7`，就能强制把高 5 位清零，
              只保留最后 3 位，得到一个 0~7 的十进制数，正好对应八进制权限

           eg.（假设某文件权限为 0754，即 rwxr-xr--）
           二进制低 9 位为：111 101 100
           i=0 (属主): a >> 6 得到 ...111。 111 & 7 = 111 (十进制 7) -> 匹配 "rwx"
           i=1 (属组): a >> 3 得到 ...111101。 101 & 7 = 101 (十进制 5) -> 匹配 "r-x"
           i=2 (其他): a >> 0 得到 ...111101100。 100 & 7 = 100 (十进制 4) -> 匹配 "r--"
        */

        switch (sign)
        {
        case 0:
            memcpy(&s[1 + i * 3], "---", 3);
            break;
        case 1:
            memcpy(&s[1 + i * 3], "--x", 3);
            break;
        case 2:
            memcpy(&s[1 + i * 3], "-w-", 3);
            break;
        case 3:
            memcpy(&s[1 + i * 3], "-wx", 3);
            break;
        case 4:
            memcpy(&s[1 + i * 3], "r--", 3);
            break;
        case 5:
            memcpy(&s[1 + i * 3], "r-x", 3);
            break;
        case 6:
            memcpy(&s[1 + i * 3], "rw-", 3);
            break;
        case 7:
            memcpy(&s[1 + i * 3], "rwx", 3);
            break;
        }
    }
    return s;
}

// 初始化
int init(filelist *a)
{
    a->len = 0;
    a->cap = 64; // 初始容量
    a->names = malloc(a->cap * sizeof(char *));
    if (a->names == NULL)
    {
        return -1; // 内存不足，申请失败
    }
    return 0;
}

// 检查&扩容
int add(filelist *a, unsigned int extra)
{
    unsigned int need = a->len + extra; // extra为1，表示需要加入一个文件，need为已有的文件数量加一
    if (need <= a->cap)
    {   // 内存充足，不做扩容，立即返回
        return 0;
    }
    unsigned int newcap = a->cap * 2; // 如果不足，空间扩大两倍
    if (newcap < need)
    {
        newcap = need; // 如果还不足，直接按照need申请
    }
    char **newnames = realloc(a->names, newcap * sizeof(char *));
    if (newnames == NULL)
    {
        return -1;
    }

    // 更新信息
    a->names = newnames;
    a->cap = newcap;
    return 0;
}

// 添加文件
int push(filelist *a, const char *name)
{

    if (add(a, 1) != 0)
    {   // 空间不足且申请内存失败
        return -1; // 添加失败
    }

    a->names[a->len] = strdup(name); // 将需要加入的文件放到堆上，并返回指针

    if (a->names[a->len] == NULL)
    {
        return -1; // strdup失，内存耗尽
    }
    a->len++; // 已经存入的文件数量加1
    return 0;
}

// 颜色函数
char *getcolor(mode_t mode)
{
    if (S_ISDIR(mode))
    {
        return "\033[34m";
    } // 目录：蓝色
    if (S_ISLNK(mode))
    {
        return "\033[36m";
    } // 链接,快捷方式：青色
    if (mode & S_IXUSR)
    {
        return "\033[32m";
    } // 可执行：绿色
    return "\033[0m"; // 普通文件：默认色
}

// 核心函数：文件读取
void do_ls(const char *path) { // path为main传入的当前路径“.”

    // 防御性拷贝：snprintf 物理上不可能越界。g_current_path 供 cmptime（-t 排序）使用
    int written = snprintf(g_current_path, sizeof(g_current_path), "%s", path);
    if (written < 0 || written >= (int)sizeof(g_current_path))
    {
        fprintf(stderr, "myls: 路径过长（%d 字节），已拒绝处理\n", written);
        return;
    }

    DIR *dir;                     // 表示当前文件夹的指针
    struct dirent *entry;

    dir = opendir(path); // 返回path的指针并赋给dir

    if (dir == NULL)
    {
        perror("opendir"); // 如果获取失败，返回NULL并输出错误原因
        return;            // 因为do_ls是void类型，无返回值
    }

    filelist list; // 定义结构体变量

    if (init(&list) != 0)
    {
        perror("init"); // 如果获取失败，输出错误原因
        closedir(dir);  // 修复：opendir 已成功，退出前必须归还文件描述符
        return;
    }


    while ((entry = readdir(dir)) != NULL)
    {   // 因为readdir会将读到的每个文件的指针存入同一内存中，所以用entry及时记录
        if (show_all == 0 && entry->d_name[0] == '.')
        {
            continue; // 如果无-a且当前文件为“.”开头的隐藏文件，跳过后续步骤
        }

        int s = push(&list, entry->d_name); // 将读到的文件名存入动态数组中

        if (s != 0)
        {
            perror("push"); // 如果失败，输出错误原因
            goto cleanup; // 跳到函数末尾统一清理：归还 fd + 释放已 push 的内存
        }
    }

    if (show_time == 1)
    {   // 如果有-t，则按时间排序，否则以名称排序
        qsort(list.names, list.len, sizeof(char *), cmptime);
    }
    else
    {
        qsort(list.names, list.len, sizeof(char *), cmpname);
    }

    if (show_r == 1)
    {   // 如果有-r，则按时间排序或名称排序完成后，反转
        char *tmp;
        for (int i = 0, j = list.len - 1; i < j; i++, j--)
        {
            tmp = list.names[i];
            list.names[i] = list.names[j];
            list.names[j] = tmp;
        }
    }

    int max_inode = 0, max_blocks = 0, max_links = 0, max_owner = 0, max_group = 0, max_size = 0;
    unsigned long sum_blocks = 0; // 求各数据的最大宽度，为-l的对齐作准备

    // 第一次遍历，查找最大值
    for (unsigned int i = 0; i < list.len; i++)
    {

        struct stat file_all;
        char full_path[4096];                                                 // 记录路径
        snprintf(full_path, sizeof(full_path), "%s/%s", path, list.names[i]); // 拼接路径至当前文件

        if (lstat(full_path, &file_all) != 0)
        {   // 获取详细信息并填入file_all结构体中
            perror(full_path);
            continue; // 信息获取失败，跳过本次循环，执行下一个文件
        }

        int w;
        // 1. 算inode宽度
        if (show_inode == 1)
        {
            w = snprintf(NULL, 0, "%lu", (unsigned long)file_all.st_ino);
            if (w > max_inode)
                max_inode = w;
        }

        // 2. 算 blocks 宽度
        if (show_blocks == 1 || show_long == 1)
        {
            w = snprintf(NULL, 0, "%lu", (unsigned long)(file_all.st_blocks) / 2);
            sum_blocks += (file_all.st_blocks + 1) / 2; // 读取到的数据是512B的数量，而显示则要1KB的数量，故要/2
            if (w > max_blocks)
                max_blocks = w;
        }

        // 3. 算长格式里各个字段的宽度
        if (show_long == 1)
        {
            // 硬链接数
            w = snprintf(NULL, 0, "%lu", (unsigned long)file_all.st_nlink);
            if (w > max_links)
                max_links = w;

            // 大小
            w = snprintf(NULL, 0, "%ld", (long)file_all.st_size);
            if (w > max_size)
                max_size = w;

            // 属主名
            struct passwd *pw = getpwuid(file_all.st_uid);
            const char *owner = pw ? pw->pw_name : "unknown"; // 如果获取失败，pw==NULL==0,三元运算符执行“unknown”
            w = snprintf(NULL, 0, "%s", owner);
            if (w > max_owner)
                max_owner = w;

            // 属组名
            struct group *gr = getgrgid(file_all.st_gid);
            const char *group = gr ? gr->gr_name : "unknown";
            w = snprintf(NULL, 0, "%s", group);
            if (w > max_group)
                max_group = w;
        }
    } // 第一次遍历结束

    if (show_long == 1 || show_blocks == 1)
    {
        printf("总计%lu\n", sum_blocks);
    }

    // 分支 1：如果带了 -l 等参数，走长格式单行输出
    if (show_long == 1 || show_blocks == 1 || show_inode == 1)
    {
        for (unsigned int i = 0; i < list.len; i++)
        {
            struct stat file_all;
            char full_path[4096];
            snprintf(full_path, sizeof(full_path), "%s/%s", path, list.names[i]);

            if (lstat(full_path, &file_all) == 0)
            {

                if (show_inode == 1)
                {
                    printf("%*lu ", max_inode, (unsigned long)file_all.st_ino);
                }

                if (show_blocks == 1)
                {
                    printf("%*lu ", max_blocks, (unsigned long)(file_all.st_blocks) / 2);
                }

                if (show_long == 1)
                {

                    // 同第一次遍历
                    struct passwd *pw = getpwuid(file_all.st_uid);
                    const char *owner_name = pw ? pw->pw_name : "unknown";
                    struct group *gr = getgrgid(file_all.st_gid);
                    const char *group_name = gr ? gr->gr_name : "unknown";

                    // 经过后续转化，年月日时间会以人类可读的形式存入数组
                    char readable_time[50];
                    struct tm *time_first = localtime(&file_all.st_mtime); // 转换为当地时间
                    if (time_first != NULL)
                    {

                        if (show_k == 1)
                        {
                            strftime(readable_time, sizeof(readable_time), "%Y年%m月%d日 %H:%M", time_first); // 转换格式
                        }
                        else
                        {
                            // 获取当前系统时间
                            time_t now = time(NULL); // 如果传入的不是空指针，会将现在距离1970年的秒数存入，NULL会使返回这个秒数

                            // 计算当前时间与文件修改时间的差值（秒）
                            double diff_seconds = difftime(now, file_all.st_mtime); // now -file_all.st_mtime

                            // 15768000 秒 = 182.5 天（半年）
                            // 并且确保 diff_seconds >= 0
                            if (diff_seconds >= 0 && diff_seconds < 15768000)
                            {
                                // 半年内：显示 月 日 时:分
                                strftime(readable_time, sizeof(readable_time), "%m月 %d %H:%M", time_first);
                            }
                            else
                            {
                                // 半年前：显示 月 日 年份（年份前两个空格为了对齐）
                                strftime(readable_time, sizeof(readable_time), "%m月 %d  %Y", time_first);
                            }
                        }
                    }
                    else
                    {
                        strcpy(readable_time, "未知时间");
                    }

                    char *power = turn_power(file_all.st_mode); // 将权限转换为人类可读
                    printf("%s ", power);                       // 打印权限，以下同上
                    printf("%*lu ", max_links, (unsigned long)file_all.st_nlink);
                    printf("%-*s ", max_owner, owner_name);
                    printf("%-*s ", max_group, group_name);
                    printf("%*ld ", max_size, (long)file_all.st_size);
                    printf("%s ", readable_time);
                }

                if (isatty(STDOUT_FILENO))
                {   // 判断当前是否为终端，决定文件名的颜色
                    printf("%s%s\033[0m", getcolor(file_all.st_mode), list.names[i]); // 以对应颜色输出
                }
                else
                {
                    printf("%s", list.names[i]); // 默认输出
                }

                // 如果是软链接，读取并打印 -> 目标
                if (S_ISLNK(file_all.st_mode)&&show_long==1)
                {
                    char link_target[4096];
                    // readlink 读取目标路径，sizeof - 1 是为了给 '\0' 留个位置防溢出
                    ssize_t link_len = readlink(full_path, link_target, sizeof(link_target) - 1);

                    if (link_len != -1)
                    {
                        link_target[link_len] = '\0'; // 极其重要：readlink 不会自动补 \0，必须手动补！
                        printf(" -> %s", link_target);
                    }
                }
                printf("\n");
            }
            else
            {
                perror("lstat");
            }
        }
    }
    else
    {   // 分支 2：如果是普通模式，不含-l,a,i等任何参数，不单行打印，直接把整个 list 交给网格排版函数，依据窗口宽度对齐
        print_grid(&list, path);
    }

    // 统一处理 -R 递归（放在最后，确保当前目录全部打印完再进子目录）
    if (show_R == 1)
    {
        for (unsigned int i = 0; i < list.len; i++)
        {
            struct stat dir_stat;
            char full_path[4096];
            snprintf(full_path, sizeof(full_path), "%s/%s", path, list.names[i]); // 拼接路径至当前文件

            if (lstat(full_path, &dir_stat) == 0 && S_ISDIR(dir_stat.st_mode))
            {   // 判断是否正常获取信息且为文件夹

                // 每个文件夹中都有其本身与父目录，避免递归反复横跳
                if (strcmp(list.names[i], ".") != 0 && strcmp(list.names[i], "..") != 0)
                {
                    printf("\n%s:\n", full_path);
                    do_ls(full_path); // 递归上面步骤
                }
            }
        }
    }

cleanup:

    for (unsigned int i = 0; i < list.len; i++)
    {
        free(list.names[i]);
    }

    free(list.names);
    closedir(dir);
}

// 多列网格排版函数
void print_grid(filelist *list, const char *path)
{
    // 获取终端宽度
    int term_width = 80; // 终端宽度，默认 80 列
    // （当 ioctl 获取失败时使用此兜底值）
    struct winsize w;    // 用于存放终端窗口大小信息的结构体
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &w) == 0)
    {
        // STDIN/STDOUT：标准输出文件描述符
        // TIOCGWINSZ  ：ioctl 命令，获取终端窗口宽度
        // &w          ：把结果写入 w 结构体
        // 若调用成功（返回 0），则用真实的终端列数覆盖默认值
        term_width = w.ws_col; // ws_col 成员 = 终端的列数（宽度）
    }

    // 找出最长的文件名
    // 列宽由最长文件名决定，保证所有名字都不会被截断或错位
    int max_name_len = 0;
    for (unsigned int i = 0; i < list->len; i++)
    {
        int len = get_display_width(list->names[i]);
        if (len > max_name_len)
            max_name_len = len; // 更新最大长度
    }

    // 计算列宽、列数和行数
    int col_width = max_name_len + 2;  // 列宽=最长文件名+2
    // 保证名字之间至少有 2 个空格间隔
    int cols = term_width / col_width; // 总列数 = 终端宽度 / 列宽（整除）
    // 装不下的余数空间舍弃
    if (cols < 1)
        cols = 1; // 文件名太长导致一列都放不下时，强制至少保留 1 列（每行只打一个名字）

    // 总行数 = 向上取整(文件数 / 列数)
    // 向上取整(a + b - 1) / b
    int rows = (list->len + cols - 1) / cols;

    // 按列优先（竖着排）打印
    // ls 的排列方式是先填满第一列，再填第二列，即列优先而非行优先，所以索引计算为 idx = 列号 * 行数 + 行号
    for (int r = 0; r < rows; r++)
    {   // 外层循环：逐行扫描

        for (int c = 0; c < cols; c++)
        {   // 内层循环：逐列扫描

            int idx = c * rows + r; // 列优先换算出对应的文件下标

            if (idx < list->len)
            {   // 越界的位置（最后一行可能不满）直接跳过

                // 拼接完整路径，后面 lstat 需要用它来获取文件属性
                char full_path[4096]; // PATH_MAX 常见的最大路径长度
                snprintf(full_path, sizeof(full_path),
                         "%s/%s", path, list->names[idx]);
                // 格式：目录路径 + '/' + 文件名
                // snprintf 防止缓冲区溢出

                struct stat dir_stat; // 存放文件属性的结构体

                // 打印带颜色的文件名
                if (lstat(full_path, &dir_stat) == 0 && isatty(STDOUT_FILENO))
                {
                    // lstat：获取文件属性
                    // isatty：判断标准输出是否连接到终端，只有在终端上才输出颜色转义序列，重定向到文件时输出颜色码会造成乱码
                    // getcolor：根据文件类型（st_mode）返回对应颜色前缀，
                    //           如目录→蓝色、可执行文件→绿色等
                    // \033[0m ：ANSI 转义序列，重置所有颜色/属性
                    printf("%s%s\033[0m",
                           getcolor(dir_stat.st_mode), // 颜色起始码
                           list->names[idx]);          // 文件名本身
                }
                else
                {

                    // 获取属性失败 或 输出不是终端 → 只打印纯文本名字
                    printf("%s", list->names[idx]);
                }

                // 补齐空格（使每列严格对齐到 col_width）最后一列后面不需要补空格
                if (c != cols - 1)
                {

                    int print_len = get_display_width(list->names[idx]);

                    // 从已打印的长度开始，一直补到列宽为止
                    // 补的数量 = col_width - print_len，最少 2 个空格

                    for (int space = print_len; space < col_width; space++)
                    {
                        printf(" ");
                    }
                }
            }
            // 若 idx >= list->len：该格为空（最后一行右侧的空缺），什么都不打印
        }
        printf("\n"); // 一行打印完毕，换行
    }
}

// 中文字符的宽度计算
int get_display_width(const char *str)
{
    int width = 0; // 最终的在屏幕显示的总列数
    mbstate_t state = {0};
    /*
    1.状态机，每次解析新字符串必须清零，mbstate_t是包含在头文件的结构体类型
    2.汉字占3个字节，无法像 char 一次读完，需要用 mbstate_t 保存读到一半的汉字字节
    */
    wchar_t wc;               // wchar_t是一个类型，与int一样占四个字节用来存放解析出来的单个宽字符
    size_t len = strlen(str); // 总字节数
    size_t i = 0;             // 当前读到了第几个字节

    while (i < len)
    {

        // 【核心】从str+i开始，尝试解析出一个宽字符，str是字符串的首地址
        // 如果成功，ret 是它吃掉的字节数（比如吃掉 3 表示碰到汉字，吃掉 1 表示碰到英文）
        size_t ret = mbrtowc(&wc, str + i, len - i, &state);
        /*
        1.四个参数：解析完成的字符存入的地址，当前解析的字节，最大阅读字节数，已阅读完但的不是ASCII存入地址
        2.mbrtowc如果成功解析出字符，返回字符字节数（如字母返回1,汉字是3），‘\0’返回0,失败则是 (size_t)-1 无符号减1，是回绕成一个巨大的正数
        */

        // 如果解析到 '\0' 或者遇到非法的 UTF-8 序列，直接退出防崩
        if (ret == (size_t)-1 || ret == (size_t)-2 || ret == 0)
            break;

        // 查表这个字符在屏幕上占几列
        int w = wcwidth(wc);
        /*
        1.计算wc的屏幕显示宽度，返回宽度2,1,0（\n等）或0，
        2.如果在main函数没有setlocale(LC_ALL, "")，则wcwidth默认只在ASCII中查表，无法识别非英文字符，wcwidth会大量返回-1
        */
        if (w > 0)
        {
            width += w; // 累加真实显示宽度
        }

        // 字节指针前进
        i += ret;
    }
    return width;
}

