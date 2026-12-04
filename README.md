# Linux `ls` 的复盘

## 一、宏观实现逻辑与架构思路

### 1.1 数据流的全链路视图

`myls` 的执行是一条**"参数解析 → 目录枚举 → 堆上快照 → 排序 → 两遍扫描算宽度 → 分支渲染 → 递归下钻 → 统一回收"**的流水线：

```mermaid
flowchart TD
    A["main: getopt 解析选项"] --> B{"optind 小于 argc ?"}
    B -->|是, 多路径| C["for 每个 argv_i 打印抬头并 do_ls"]
    B -->|否| D["do_ls 当前目录"]
    C --> E["do_ls: opendir path"]
    D --> E
    E --> F["readdir 循环, push 到 filelist 堆数组"]
    F --> G{"show_time ?"}
    G -->|1| H["qsort + cmptime"]
    G -->|0| I["qsort + cmpname"]
    H --> J{"show_r ? 反转指针数组"}
    I --> J
    J --> K["第一遍遍历: lstat 算 max 宽度 与 sum_blocks"]
    K --> L{"长格式分支 ?"}
    L -->|长格式参数| M["逐行 printf: inode/blocks/权限/属主/组/大小/时间/颜色/链接目标"]
    L -->|否| N["print_grid: ioctl 取列宽, 计算 cols/rows, 列优先输出"]
    M --> O{"show_R ? 排除 . 和 .. 后递归 do_ls 子目录"}
    N --> O
    O --> P["free 每个 names_i, 再 free names, 再 closedir"]
```


分析：

1. **文件名在进入排序前就被 `strdup` 深拷贝到堆上**，而不是保存 `readdir` 返回的 `struct dirent *`。这是整个内存模型正确性的基石（后文 §1.3 与 §五展开）。
2. **排序操作的是"指针数组"**，不是结构体数组。`qsort` 的 `size` 参数是 `sizeof(char *)`，交换成本是指针级的 O(1)。
3. **宽度计算采用"两遍扫描"**：第一遍只算最大值不输出，第二遍用 `%*d` / `%-*s` 动态宽度格式化输出。这是 Unix 工具实现列对齐的标准范式。
4. **`-R` 递归被放在 `do_ls` 末尾**，确保"当前目录全部打印完 → 再进子目录"，顺序与 GNU `ls -R` 一致。

### 1.2 参数解析层：`getopt` 与多路径分发

`main` 中一行：

```c
while ((opt = getopt(argc, argv, "alistrRk")) != -1)
```

`optstring = "alistrRk"` 中**没有任何冒号**，意味着所有选项都是"无参数开关"。`getopt` 每次返回一个选项字符并写入对应全局标志（`show_all/show_long/show_inode/...`），解析完毕返回 `-1`。

此时 `optind` 已经指向**第一个非选项参数**。GNU `getopt` 的默认行为会对 `argv` 做**置换（permutation）**：把所有选项挪到前面、非选项挪到后面，因此 `optind` 之后必然是连续的路径列表：

```c
if (optind < argc)
{
    int sumpaths = argc - optind;
    for (int i = optind; i < argc; i++)
    {
        if (sumpaths > 1)
        {
            if (i > optind) printf("\n");   // 目录之间空一行
            printf("%s:\n", argv[i]);       // 打印抬头
        }
        do_ls(argv[i]);
    }
}
else
{
    do_ls(".");
}
```

> **细节**：多路径时才打印 `路径:` 抬头，单路径时静默——这与 GNU `ls` 的行为完全一致。

### 1.3 目录枚举层：`opendir/readdir` 与 `filelist` 堆快照

`do_ls` 的核心循环：

```c
dir = opendir(path);
while ((entry = readdir(dir)) != NULL)
{
    if (show_all == 0 && entry->d_name[0] == '.') continue;  // 过滤隐藏文件
    if (push(&list, entry->d_name) != 0) { perror("push"); return; }
}
```

这里有一个易错点：**`readdir` 返回的 `struct dirent *` 指向的是目录流内部的共享缓冲区，下一次调用会覆盖它**。如果直接把 `entry->d_name` 存进数组，最终所有元素都会退化为最后一个文件名。

`push()` 用 `strdup(name)` 做了深拷贝，把文件名快照到独立的堆块上：

```c
a->names[a->len] = strdup(name);   // malloc(strlen+1) + memcpy
```

于是 `filelist` 持有一份**与目录流解耦的文件名快照**，后续的排序、lstat、渲染都基于这份快照，与目录流状态彻底无关。这也是 Valgrind 0 泄漏的前提——每个 `strdup` 都有对应的 `free`（§五详述）。

### 1.4 排序层：双比较器 + 指针反转

```c
if (show_time == 1) qsort(list.names, list.len, sizeof(char *), cmptime);
else                qsort(list.names, list.len, sizeof(char *), cmpname);

if (show_r == 1) { /* 双指针反转 list.names 中的指针顺序 */ }
```

- `cmpname` 用 `strcmp(*(const char **)a, *(const char **)b)`。注意**强制转换为 `const char **` 再解引用**：`qsort` 传给比较器的是"数组元素的地址"，而数组元素是 `char *`，所以参数是 `char **` 级别。
- `cmptime` 内部对两个文件名做 `lstat` 取 `st_mtime`，新文件在前（降序），时间相同则回退到 `strcmp` 保证稳定性。
- `-r` 不做重新排序，而是对排好的**指针数组原地反转**，O(n) 且零额外分配。

> 关于 `-r` 与系统 `ls -r` 的顺序差异（`strcmp` vs `strcoll` 的 locale 冲突），另见《myls_r_顺序差异分析》一文。

### 1.5 宽度预计算层：两遍扫描

第一遍遍历只做测量，不输出任何字符：

```c
for (i = 0; i < list.len; i++) {
    lstat(full_path, &file_all);
    if (show_inode)  max_inode  = max(max_inode,  snprintf(NULL,0,"%lu",st_ino));
    if (show_blocks) max_blocks = max(max_blocks, snprintf(NULL,0,"%lu",st_blocks/2));
    if (show_long) {
        max_links  = max(..., st_nlink);
        max_size   = max(..., st_size);
        max_owner  = max(..., strlen(getpwuid(uid)->pw_name));
        max_group  = max(..., strlen(getgrgid(gid)->gr_name));
    }
    sum_blocks += (st_blocks + 1) / 2;   // 总块数累计
}
printf("总计%lu\n", sum_blocks);
```

第二遍遍历才用 `printf("%*lu ", max_inode, ino)` 这类**动态宽度格式**输出。整套对齐逻辑因此是"数据驱动"的：有多少位数字就占多少列，属主名多长就留多宽，不依赖魔法数字。


### 1.6 输出层：长格式 vs 网格排版

- **长格式分支**（`-l || -s || -i`）：逐行输出。`-i` 打 inode，`-s` 打块数，`-l` 打权限/链接数/属主/组/大小/时间/颜色/软链接目标。
- **网格分支**（默认）：交给我们自己实现的 `print_grid`，按终端宽度竖排多列（§四.2）。

两条分支都只负责"当前目录"，`-R` 的递归统一在其后处理，保证输出顺序的确定性。

---

## 二、头文件的精准引入与底层映射

头文件不是"函数声明的合集"，而是**内核/库向用户态暴露的数据结构与 ABI 契约**。逐个拆开看。

源码第一行 `#define _XOPEN_SOURCE 700` 本身不是头文件，却是所有头文件能被正确"解锁"的开关。glibc 默认只暴露 C 标准 + POSIX 基础接口，而 `strdup`、`lstat` 等属于 XSI 扩展，在严格 C99 模式下会被隐藏（触发 implicit declaration 警告）。定义为 700（对应 POSIX.1-2008 / XSI）后，glibc 的 `<features.h>` 才会打开 `__USE_XOPEN2K8` 等内部宏，这些函数的原型才在后续头文件中可见。**这个宏必须放在所有 `#include` 之前**——位置错了，展开顺序就不生效。这是系统编程里"看得见的函数"与"看不见的函数"的分水岭。

### 2.1 `<dirent.h>`：`DIR` 目录流与 `struct dirent`

`DIR` 是一个**不透明类型（opaque type）**，其真实定义在 glibc 内部（`struct __dirstream`），对用户隐藏：

```c
// glibc 内部近似（bits/types/struct_dirstream.h）
struct __dirstream {
    int    fd;          // opendir 打开的目录文件描述符
    off_t  offset;      // 当前读取位置
    size_t allocation;  // 内部缓冲区容量
    char  *data;        // 存放 dirent 记录的缓冲区
    size_t size;        // 缓冲区有效字节数
    size_t offset;      // 缓冲区内游标
    ...
};
typedef struct __dirstream DIR;
```

`readdir` 每次从这个缓冲区里解析出一条记录，返回 `struct dirent *`：

```c
struct dirent {
    ino_t          d_ino;     // 目录项 inode 号
    off_t          d_off;     // 到下一项的偏移（用于 seekdir）
    unsigned short d_reclen;  // 本记录长度
    unsigned char  d_type;    // 文件类型（DT_DIR/DT_LNK...，部分 FS 为 DT_UNKNOWN）
    char           d_name[256]; // 文件名（实际有效长度由 d_reclen 决定）
};
```

**关键点**：`d_name` 是固定长度数组，但有效字符到 `'\0'` 为止。整个 `struct dirent` 缓冲区由 `DIR` 持有并复用——这正是必须深拷贝的底层原因。

### 2.2 `<sys/stat.h>`：`struct stat` 布局与类型宏的位掩码原理

`lstat(path, &file_all)` 把内核 inode 元数据填充到 `struct stat`（x86_64 / glibc 典型布局）：

```c
struct stat {
    dev_t     st_dev;      // 所在设备
    ino_t     st_ino;      // inode 号        → -i
    nlink_t   st_nlink;    // 硬链接数        → -l
    mode_t    st_mode;     // 文件类型 + 权限 → turn_power/getcolor
    uid_t     st_uid;      // 属主 UID        → getpwuid
    gid_t     st_gid;      // 属组 GID        → getgrgid
    off_t     st_size;     // 字节大小        → -l
    blksize_t st_blksize;  // 文件系统 I/O 块大小
    blkcnt_t  st_blocks;   // 分配的 512B 块数 → -s / 总计
    time_t    st_atime;    // 访问时间
    time_t    st_mtime;    // 修改时间        → -t / 时间显示
    time_t    st_ctime;    // 状态变更时间
};
```

`st_mode` 是一个**位域打包**的整数，高 4 位表示文件类型，低 9 位表示权限：

```
 15 14 13 12 | 11 10 9 | 8 7 6 | 5 4 3 | 2 1 0
    类型位   | 特殊位  | 属主rwx | 属组rwx | 其他rwx
   (S_IFMT)  | setuid等|   U     |   G     |   O
```

类型判断宏的本质是**掩码比较**：

```c
#define S_IFMT   0170000   // 0xF000，类型掩码
#define S_IFDIR  0040000   // 0x4000，目录
#define S_IFREG  0100000   // 0x8000，普通文件
#define S_IFLNK  0120000   // 0xA000，符号链接
#define S_ISDIR(m)  (((m) & S_IFMT) == S_IFDIR)
#define S_ISLNK(m)  (((m) & S_IFMT) == S_IFLNK)
#define S_ISREG(m)  (((m) & S_IFMT) == S_IFREG)
```

源码中 `turn_power()` 与 `getcolor()` 全部依赖这些宏，因此**必须在 `lstat` 而非 `stat` 的基础上调用**（§三.2）。

### 2.3 `<unistd.h>`：系统调用封装与 `getopt` 机制

这个头文件是 POSIX 的"杂项接口大集合"，本项目用到四类能力：

| 函数 | 作用 | 底层性质 |
|------|------|----------|
| `getopt` | 命令行选项解析 | 库函数，操作全局 `optind/optarg/opterr/optopt` |
| `readlink` | 读取符号链接目标 | 系统调用 `sys_readlink` 的包装 |
| `isatty` | 判断 fd 是否为终端 | 通过 `tcgetattr` ioctl 探测 |
| `STDOUT_FILENO` | 标准输出 fd = 1 | 宏常量 |

需要澄清一个常见误解：`readlink`、`isatty`（以及声明在 `<sys/stat.h>` 的 `lstat`）在 glibc 里都是**库函数包装器（wrapper）**，它们最终通过 `syscall()` 陷入内核。用户态调用的是 libc 符号，内核态执行的是真正的系统调用。

### 2.4 `<pwd.h>` & `<grp.h>`：UID/GID → 字符串的映射与静态内存陷阱

```c
struct passwd *getpwuid(uid_t uid);
struct group  *getgrgid(gid_t gid);
```

这两个函数从 `/etc/passwd`、`/etc/group`（或 NSS 后端：LDAP、NIS、systemd-resolved）中把数字 ID 映射成可读名字。

> **致命陷阱**：它们返回的是**指向函数内部静态存储区的指针**。下一次调用 `getpwuid`/`getgrgid`（甚至其他 NSS 查询）可能覆盖同一块内存。因此：
> - **绝不能**把多个返回值指针保存下来留到后面一起用；
> - 源码中只在"紧接着的 `snprintf` 宽度计算"和"紧接着的 `printf`"中立即消费，属于正确用法；
> - 多线程场景必须用可重入版本 `getpwuid_r`/`getgrgid_r`；
> - 查询失败返回 `NULL`，源码用 `pw ? pw->pw_name : "unknown"` 做了兜底——这是必要的防御，NSS 配置异常或 UID 无对应记录时极易触发。

### 2.5 `<sys/ioctl.h>`：`ioctl` 与 `TIOCGWINSZ`

```c
int ioctl(int fd, unsigned long request, ...);
```

`ioctl` 是"系统调用中的瑞士军刀"，`request` 编码了操作类型、数据方向和缓冲区大小。`TIOCGWINSZ`（**T**erminal **IO**ctl **G**et **WIN**dow **S**i**Z**e）请求内核从 tty 驱动中读取当前窗口尺寸，写入 `struct winsize`：

```c
struct winsize {
    unsigned short ws_row;     // 行数
    unsigned short ws_col;     // 列数    ← 我们只关心这个
    unsigned short ws_xpixel;  // 像素宽
    unsigned short ws_ypixel;  // 像素高
};
```

源码中的用法：

```c
int term_width = 80;                       // 兜底值
struct winsize w;
if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &w) == 0)
    term_width = w.ws_col;
```

> **为什么必须有兜底值**：当输出被重定向到管道或文件时，stdout 不是 tty，`ioctl` 返回 `-1` 且 `errno=ENOTTY`。此时若直接用未初始化的 `w.ws_col`，会除零或得到荒谬列数。80 列是传统终端默认值。

### 2.6 `<locale.h>` & `<wchar.h>`：本地化与多字节转换

`main` 第一行：

```c
setlocale(LC_ALL, "");
```

`""` 表示**从环境变量读取本地化设置**（`LANG/LC_ALL/LC_CTYPE`）。这一步是整个中文宽度计算能工作的前置条件：

- 默认情况下 C locale 只认识 ASCII 单字节编码，`mbrtowc` 遇到 UTF-8 汉字会判定为非法序列并返回 `(size_t)-1`，`wcwidth` 对非 ASCII 返回 `-1`。
- 调用 `setlocale(LC_ALL, "")` 后，glibc 加载 UTF-8 的 `gconv` 转换模块，`mbrtowc` 才能正确把 3 字节序列解析为一个 `wchar_t`，`wcwidth` 才能查到该字符的东亚宽度属性。

`wchar.h` 提供的 `mbstate_t`（转换状态）、`wchar_t`（宽字符容器）、`mbrtowc`（多字节→宽字符）与 `wchar.h` 声明的 `wcwidth`，共同构成"字节流 → 显示列数"的转换链。详见 §三.4、§三.5。

---

## 三、核心库函数/系统调用的硬核剖析（重点）

### 3.1 `getopt` 与 `optind`：选项解析与参数游标

```c
int getopt(int argc, char *const argv[], const char *optstring);
extern char *optarg;   // 带参数选项的参数值（本项目未用到）
extern int optind;     // 下一个待处理的 argv 下标
extern int opterr;     // 是否自动打印错误信息（默认 1）
extern int optopt;     // 最后一个未知选项字符
```

**返回值**：
- 成功：返回选项字符（如 `'a'`、`'l'`）；
- 遇到 `optstring` 中不存在的选项：返回 `'?'`；
- 选项需要参数但缺失：返回 `'?'`（若 optstring 首字符为 `:` 则返回 `':'`）；
- 解析结束：返回 `-1`。

**`optind` 的核心机制**：它是一个**全局游标**，初始为 1（跳过程序名）。每消费一个选项或选项参数就前移。GNU 实现还会在解析过程中**重排 argv**（把非选项参数推到尾部），所以循环退出后 `[optind, argc)` 就是干净的"路径参数区"。

**防坑指南**：
1. `getopt` 只能用一次。若要二次解析（如先扫描再正式处理），必须手动把 `optind = 1` 重置——且 GNU 重排后 argv 顺序已变，通常应改用 `getopt_long` 或直接手写。
2. `optstring` 中字符的顺序**不影响解析**，但大小写敏感：`'R'` 与 `'r'` 是两个完全不同的开关（本项目分别代表"递归"和"反转"）。
3. GNU `getopt` 的 `argv` 重排与 `optind` 游标都是有状态的，本项目一次性消费完所有选项、不重复调用，因此安全。

### 3.2 `lstat` vs `stat`：为什么绝不能穿透软链接

```c
int stat  (const char *pathname, struct stat *statbuf);
int lstat (const char *pathname, struct stat *statbuf);
// 成功返回 0，失败返回 -1 并设置 errno
```

二者的**唯一区别**在于遇到符号链接时：

| 函数 | 遇到 symlink 的行为 | `st_mode` 体现 |
|------|--------------------|----------------|
| `stat` | **跟随（dereference）**到目标文件，返回目标的元数据 | 目标的 `S_IFDIR/S_IFREG...` |
| `lstat` | **不跟随**，返回链接本身的元数据 | `S_IFLNK`，`st_size` = 目标路径字符串长度 |

**为什么 `ls` 必须用 `lstat`**：

1. `ls` 要展示的是**目录项本身**，而不是它指向的实体。若用 `stat`，符号链接永远被解析成目标，`S_ISLNK(st_mode)` 永远为假，源码中"打印 `-> 目标路径`"的分支彻底失效。
2. 更危险的是**断链（dangling symlink）**：`stat` 会失败返回 `-1`（`ENOENT`），导致该文件被当作错误跳过；`lstat` 依然能成功返回链接自身信息，`ls` 才能把它列出来。
3. 类型着色也依赖 `lstat`：`getcolor()` 通过 `S_ISLNK` 给青色、`S_ISDIR` 给蓝色，穿透后就全乱了。

**`st_blocks` 为什么要 `/2`**：

`st_blocks` 的单位是 **512 字节的块数**（POSIX 规定），而 `ls -s` 传统上以 **1KB 块**显示。因此需要除以 2：

```c
printf("%*lu ", max_blocks, (unsigned long)(file_all.st_blocks) / 2);
sum_blocks += (file_all.st_blocks + 1) / 2;   // 总计：向上取整
```

> **细微不一致的观察**：显示处用 `st_blocks / 2`（向下取整），总计处用 `(st_blocks + 1) / 2`（向上取整）。对于奇数块文件，两者会有 1 的差异。GNU `ls` 的 `total` 是对所有 `st_blocks` 求和后再统一除以 2（并向上取整到 1K），而非逐项取整后累加。这属于可优化点，但不影响核心功能。

### 3.3 `readlink`：为什么它不会自动补 `\0`

```c
ssize_t readlink(const char *pathname, char *buf, size_t bufsiz);
// 成功：返回写入 buf 的字节数（不含 '\0'）
// 失败：返回 -1 并设置 errno
```

**设计原因**：符号链接的目标在内核里是**任意字节序列**（不是 C 字符串），API 设计为"原样返回写入长度"，由调用者决定如何处置结尾。因此**它绝不追加 `'\0'`**。源码的处理是教科书式的：

```c
char link_target[4096];
ssize_t link_len = readlink(full_path, link_target, sizeof(link_target) - 1);
if (link_len != -1) {
    link_target[link_len] = '\0';   // 手动补终止符
    printf(" -> %s", link_target);
}
```

**不补的后果**：`printf("%s", link_target)` 会从 `buf` 开始一直读内存直到偶然遇到一个 `\0` 字节——这是典型的**越界读（buffer over-read）**，输出随机乱码，甚至触发段错误（SIGSEGV）。Valgrind 会报 `Invalid read`。

**防坑指南**：
1. `sizeof(buf) - 1` 预留最后一个字节给 `\0`。若传 `sizeof(buf)`，当链接目标长度恰好等于 buf 大小时，`link_target[link_len]` 就写到数组外了——栈溢出。
2. `readlink` 在目标过长时**静默截断**（返回 `bufsiz` 字节），不报错。若需检测截断，可判断 `link_len == bufsiz - 1` 并考虑动态扩容。
3. 必须用 `lstat` 确认是链接后再调 `readlink`，对普通文件调用会返回 `EINVAL`。

### 3.4 `mbrtowc`：多字节转宽字符的状态机机制

```c
size_t mbrtowc(wchar_t *pwc, const char *s, size_t n, mbstate_t *ps);
```

这是 UTF-8 正确解析的核心。四个参数各有深意：

| 参数 | 含义 | 本项目用法 |
|------|------|-----------|
| `pwc` | 输出宽字符的指针；为 `NULL` 时只验证不存储 | `&wc` |
| `s` | 指向待解析多字节序列的指针 | `str + i` |
| `n` | 最多可读取的字节数（防止越界） | `len - i` |
| `ps` | 转换状态对象；为 `NULL` 时用内部静态状态 | `&state`（每次清零） |

**返回值的完整语义**：

| 返回值 | 含义 |
|--------|------|
| `0` | 解析到了 `'\0'`（字符串结束） |
| `1..n` | 成功，返回本次消耗的**字节数**（ASCII=1，汉字=3） |
| `(size_t)-1` | **非法序列**（编码错误），`errno=EILSEQ`，状态未定义 |
| `(size_t)-2` | **序列不完整**：`n` 太小，一个字符没读完，需更多字节；状态已保留部分解析结果 |

**状态机的必要性**：UTF-8 是变长编码（1~4 字节）。如果一次 `n` 不够（比如跨缓冲区边界读到半个汉字），`mbrtowc` 会把已读字节的解析进度存入 `mbstate_t`，下次带着同一 `ps` 继续调用即可接续。源码里 `mbstate_t state = {0}` 每次解析新字符串时清零，正是为了避免上一次的残留状态污染。

**防崩处理**：

```c
size_t ret = mbrtowc(&wc, str + i, len - i, &state);
if (ret == (size_t)-1 || ret == (size_t)-2 || ret == 0) break;
if (w > 0) width += w;
i += ret;
```

- `(size_t)-1` 是无符号数回绕成的巨大值（≈ `SIZE_MAX`）。若不判断而直接 `i += ret`，`i` 会瞬间变成天文数字，后续访问 `str + i` 必然越界——**这是最典型的内存越界**。
- `(size_t)-2` 同样是巨大值，且本处 `n = len - i` 已覆盖剩余全部字节，理论上不该出现；但保留判断是防御性编程的素养（万一未来改动 `n` 的来源）。
- `ret == 0` 表示遇到 `\0`，正常终止。
- 只有 `w > 0` 才累加宽度——忽略宽度为 0 的组合字符和控制字符。

### 3.5 `wcwidth`：Unicode `EastAsianWidth` 属性与返回值

```c
int wcwidth(wchar_t wc);
```

它查询 Unicode 标准中的 **East Asian Width** 属性表（UAX #11），决定一个宽字符在终端上占几列：

| 返回值 | 含义 | 典型字符 |
|--------|------|----------|
| `0` | 零宽度（组合字符、控制字符） | 组合重音、零宽空格 |
| `1` | 半角/窄字符 | ASCII 字母、数字、部分拉丁扩展 |
| `2` | 全角/宽字符 | 汉字、日文假名、韩文、全角标点 |
| `-1` | 不可打印字符 | 控制码、未分配码点 |

**属性映射规则**：
- `W`（Wide）、`F`（Fullwidth）→ 返回 `2`；
- `A`（Ambiguous，如 `Ω`、`·`）→ **glibc 的 `wcwidth` 一律返回 `1`**，不随 CJK locale 变化；部分第三方库/终端会按 `2` 处理，这正是中文排版中偶发 1 列误差的来源之一；
- `Na`（Narrow）、`H`（Halfwidth）、`N`（Neutral）→ 返回 `1`；
- 组合标记（Mn/Me）→ 返回 `0`。

**前置依赖**：必须 `setlocale(LC_ALL, "")`。否则默认 C locale 下，所有非 ASCII 字符都被视为不可打印，`wcwidth` 返回 `-1`，中文列宽计算全部失效——网格排版将彻底错位。源码把 `setlocale` 放在 `main` 第一行，正是为此。

### 3.6 `difftime` 与 `time`：时间戳运算与"半年法则"

```c
time_t time(time_t *tloc);              // 返回自 epoch 起的秒数
double difftime(time_t t1, time_t t0);  // 返回 t1 - t0 的秒数（double）
```

**为什么不能直接 `now - mtime`**：

1. **类型不保证**：C 标准并未规定 `time_t` 必须是整数——它可以是任意算术类型（POSIX 通常是 `long`，但标准允许结构体表示）。直接相减不可移植。
2. **溢出风险**：即便 `time_t` 是 64 位整数，两个极值相减也可能溢出 `time_t`；`difftime` 返回 `double`，动态范围远大于整数，规避溢出。
3. **语义清晰**：`difftime` 明确表达"时间间隔"，编译器和读者都能理解意图。

**"半年法则"的实现**：

```c
double diff_seconds = difftime(now, file_all.st_mtime);
if (diff_seconds >= 0 && diff_seconds < 15768000) {
    strftime(readable_time, sizeof(readable_time), "%m月 %d %H:%M", time_first);
} else {
    strftime(readable_time, sizeof(readable_time), "%m月 %d  %Y", time_first);
}
```

`15768000 = 182.5 × 86400 = (365/2) × 86400`，即**半年（182.5 天）的秒数**。这与 GNU `ls` 的显示策略思路一致：
- 修改时间在最近半年内 → 显示 `月 日 时:分`（因为年份信息冗余）；
- 半年前或**未来时间**（`diff < 0`）→ 显示 `月 日 年份`（补上年份，同时预留空格对齐）。

> 注意 `diff_seconds >= 0` 这个条件：未来时间戳（系统时钟回拨或文件来自未来）被归入"显示年份"分支，避免显示一个语义不明的未来"时:分"。

### 3.7 `snprintf(NULL, 0, ...)`：零分配的宽度预计算

```c
int snprintf(char *str, size_t size, const char *format, ...);
// 返回：若 size 足够，本应写入的字符数（不含结尾 '\0'）
```

**底层原理**：C99 §7.19.6.5 规定——当 `str == NULL` 且 `size == 0` 时，**不写入任何字节，但仍完整执行格式化逻辑并返回所需字符数**。

**源码用法**：

```c
w = snprintf(NULL, 0, "%lu", (unsigned long)file_all.st_ino);
if (w > max_inode) max_inode = w;
```

**优势**：
1. **安全**：完全不触碰缓冲区，不存在溢出；
2. **精确**：与最终 `printf("%*lu", max_inode, ino)` 使用同一套格式化规则，宽度绝对一致；
3. **简洁**：无需手写 `itoa` 或循环数位数。

**配合动态宽度**：`%*d` 中的 `*` 表示宽度由参数提供（`printf("%*lu", max_inode, ino)` 右对齐），`%-*s` 表示左对齐（`printf("%-*s", max_owner, owner_name)`）。两遍扫描 + 动态宽度 = 完美列对齐。

---

## 四、关键性思路

### 4.1 权限的位运算查表法

`turn_power()` 的核心一行：

```c
int sign = (a >> (6 - i * 3)) & 7;
```

`a` 是 `st_mode`，其低 9 位是权限。以 `0754`（`rwxr-xr--`）为例，二进制低 9 位为 `111 101 100`：

```
i=0 (属主): a >> 6  → ...111    ; & 7 (0b111) → 111 (7) → "rwx"
i=1 (属组): a >> 3  → ...111101 ; & 7         → 101 (5) → "r-x"
i=2 (其他): a >> 0  → ...111101100 ; & 7      → 100 (4) → "r--"
```

**逐步拆解**：
1. `a >> (6 - i*3)`：把目标权限组右移到最低 3 位。i=0 移 6 位拿属主，i=1 移 3 位拿属组，i=2 移 0 位拿其他。
2. `& 7`（即 `& 0b111`）：7 的二进制是 `0111`，与操作把更高位全部清零，只保留最低 3 位，得到 0~7 的八进制值。

**`switch` 查表的优势**：

```c
switch (sign) {
    case 0: memcpy(&s[1 + i*3], "---", 3); break;
    case 1: memcpy(&s[1 + i*3], "--x", 3); break;
    // ... case 7: "rwx"
}
```

- **O(1) 映射**：8 种权限组合直接映射到 3 字符串常量，无循环、无字符串拼接；
- **零分配**：结果写入 `static char s[11]`（1 类型位 + 9 权限位 + `\0`），无 `malloc`；
- **可读性**：`rwx/r-x/r--` 一目了然，比"按位与 `S_IRUSR` 再拼字符"更易维护；
- **`memcpy` 定长 3 字节**：比 `strcpy` 更安全高效（不依赖 `\0` 扫描）。

**文件类型位**：`s[0]` 由 `S_ISDIR/S_ISLNK/S_ISREG` 决定，分别输出 `d/l/-`，其余为 `?`。注意 `s[10] = '\0'` 提前设置，保证任何分支下字符串都正确终止——又一处防御性细节。

### 4.2 网格排版算法：列优先遍历的数学推导

`print_grid()` 是本项目最"算法化"的部分。

**Step 1 — 用显示宽度而非字节长度**：

```c
int col_width = max_name_len + 2;   // get_display_width 用 wcwidth 算真实显示列数
```

中文名 `项目.md` 的字节长度是 9，但显示宽度是 7（2 个汉字各占 2 列，加上 `.md` 三个英文字符各占 1 列）。若用 `strlen` 算宽度，中文列会错位。所以用 `get_display_width`（§3.4/§3.5）计算**终端列数**。

**Step 2 — 计算列数与行数**：

```c
int cols = term_width / col_width;        // 终端宽度 ÷ 列宽
if (cols < 1) cols = 1;                   // 防御：文件名太长时至少 1 列
int rows = (list->len + cols - 1) / cols; // 向上取整
```

向上取整公式 `(a + b - 1) / b` 的妙处：整数除法向下取整，分子加 `b-1` 后，只要有余数就会"进位"到下一个整数。例如 `(10 + 3 - 1)/3 = 12/3 = 4`，而 `10/3 = 3`——正确得到"10 个元素、3 列需要 4 行"。

**Step 3 — 列优先索引推导**：

```c
for (int r = 0; r < rows; r++)
    for (int c = 0; c < cols; c++) {
        int idx = c * rows + r;
        if (idx < list->len) printf(...);
    }
```

GNU `ls` 的排列方式是**列优先（column-major）**：先填满第一列，再填第二列。假设 `len=10, cols=3, rows=4`，排布如下：

```
列0      列1      列2
[0]      [4]      [8]     ← r=0
[1]      [5]      [9]     ← r=1
[2]      [6]      (空)    ← r=2
[3]      [7]      (空)    ← r=3
```

第 `c` 列的起始索引是 `c * rows`，该列第 `r` 行就是 `c * rows + r`。但**打印是按行输出**（终端只能一行一行写），所以外层循环 `r`、内层循环 `c`，用 `idx = c*rows + r` 把"行优先的打印顺序"映射到"列优先的数据布局"。这是理解整个算法的钥匙。

**Step 4 — 补齐空格**：对非最后一列，用 `get_display_width` 计算已打印宽度，补齐到 `col_width`；最后一列不补（避免行尾冗余空格）。`idx >= list->len` 的格子跳过（最后一行右侧空缺）。

### 4.3 颜色重定向剥离：`isatty(STDOUT_FILENO)`

```c
if (isatty(STDOUT_FILENO)) {
    printf("%s%s\033[0m", getcolor(file_all.st_mode), list.names[i]);
} else {
    printf("%s", list.names[i]);
}
```

**原理**：`isatty(fd)` 内部对 fd 执行 `tcgetattr` 风格的 ioctl。若 fd 是终端返回 1；是普通文件、管道、socket 则返回 0。

**为什么要判断**：ANSI 转义序列（如 `\033[34m`）是**终端解释的控制码**，不是可打印文本。若 `myls > out.txt`，未判断时会把 `\033[34m` 这类字节写进文件，用 `cat` 查看时就是乱码（或触发终端意外变色）。`isatty` 判断是 Unix 工具"仅在交互终端着色"的标准实践（GNU `ls --color=auto` 同理）。

**颜色方案**：
- `\033[34m` 蓝色 → 目录
- `\033[36m` 青色 → 符号链接
- `\033[32m` 绿色 → 可执行文件（`S_IXUSR`）
- `\033[0m` → 重置属性（每次着色后必须重置，防止污染后续输出）

> 可优化点：`getcolor` 用 `S_IXUSR` 判断可执行，只看属主执行位。GNU `ls` 的标准是"任一执行位有效即着色"（`S_IXUSR || S_IXGRP || S_IXOTH`），对 `rwxr--r--` 这类文件更宽容。

### 4.4 自定义扩展：`-k` 强制完整时间

源码增加了一个 GNU `ls` 没有的 `-k` 开关：

```c
if (show_long == 0 && show_k == 1) show_k = 0;  // 无 -l 时 -k 无意义，自动关闭
```

在 `-l` 输出时间时：

```c
if (show_k == 1)
    strftime(readable_time, sizeof(readable_time), "%Y年%m月%d日 %H:%M", time_first);
else {
    // 半年法则：月日时分 / 月日年份
}
```

**设计动机**：默认"半年法则"用精简格式节省列宽，但调试或审计时经常需要看到**完整日期（含年份）和精确到分钟的时间**。`-k` 提供"强制完整格式"的逃生舱，且不破坏默认的紧凑排版。

**工程细节**：`show_k` 在 `-l` 缺席时被显式清零——这是一个**参数合法性归一化**处理，避免无效开关产生副作用。这种"开关间依赖关系的显式校验"是命令行工具健壮性的体现。

---

## 五、防御性内存管理

### 5.1 `filelist`：动态数组的扩容策略与深拷贝

```c
typedef struct filelist {
    char **names;         // 指向堆上 char* 数组的指针
    unsigned int len;     // 当前元素数
    unsigned int cap;     // 当前容量
} filelist;
```

这是手写的"动态数组（vector）"抽象，三要素齐备。

**翻倍扩容（doubling）**：

```c
int add(filelist *a, unsigned int extra) {
    unsigned int need = a->len + extra;
    if (need <= a->cap) return 0;            // 容量够，直接返回
    unsigned int newcap = a->cap * 2;         // 翻倍
    if (newcap < need) newcap = need;         // 一次加多个时的兜底
    char **newnames = realloc(a->names, newcap * sizeof(char *));
    if (newnames == NULL) return -1;          // 失败时原指针仍有效（realloc 语义）
    a->names = newnames;
    a->cap = newcap;
    return 0;
}
```

- **均摊 O(1)**：翻倍使扩容次数呈对数级，n 次 `push` 的总复制成本是 O(n)（几何级数求和），均摊到每次是 O(1)。若每次只加 1 个容量，总成本是 O(n²)。
- **初始容量 64**：`init` 中 `cap=64`，小目录零扩容。
- **`realloc` 的正确用法**：用临时指针接收，失败时**原 `a->names` 仍然有效**（`realloc` 失败不释放原块），直接赋值 `a->names = realloc(...)` 会导致原指针丢失、内存泄漏。这是经典的防御性写法。

**`strdup` 深拷贝**：每个文件名独立 `malloc(strlen+1)`，与 `readdir` 的共享缓冲区解耦（§1.3、§2.1）。`push` 里对 `strdup` 返回值做 `NULL` 检查，内存耗尽时返回 `-1` 由 `do_ls` 用 `perror("push")` 报告。

### 5.2 递归排除 `.` 与 `..`：防止栈溢出

```c
if (show_R == 1) {
    for (i = 0; i < list.len; i++) {
        // ... lstat 判断 S_ISDIR ...
        if (strcmp(list.names[i], ".") != 0 &&
            strcmp(list.names[i], "..") != 0) {
            printf("\n%s:\n", full_path);
            do_ls(full_path);
        }
    }
}
```

每个目录都包含两个特殊目录项：
- `.` → 指向自身；
- `..` → 指向父目录。

若不加排除，`-R` 递归会在"当前目录 → `.` → 当前目录 → ..."或"父 ↔ 子"之间无限循环，每次递归都在栈上分配新的 `filelist`、`full_path[4096]` 等局部变量，**迅速耗尽栈空间触发 SIGSEGV（栈溢出）**。

**特别要注意**：默认 `show_all == 0` 时，`.` 和 `..` 因首字符为 `'.'` 已在 `readdir` 循环里被过滤。但**一旦启用 `-a`，它们就会进入 `list`**——所以 `-R` 分支里的 `strcmp` 排除是**必须的独立防线**，不能依赖前面的隐藏文件过滤。这种"双重保险"正是防御性编程的精髓。

### 5.3 释放顺序与 Valgrind 0 泄漏的实现细节

```c
for (unsigned int i = 0; i < list.len; i++) {
    free(list.names[i]);   // ① 先释放每个 strdup 出来的文件名
}
free(list.names);          // ② 再释放 names 指针数组本身
closedir(dir);             // ③ 关闭目录流，释放 DIR 内部缓冲区与 fd
```

**顺序不可颠倒**：
- 必须先 `free(list.names[i])` 再 `free(list.names)`。若先释放 `names` 数组，保存在其中的每个 `char *` 指针就永久丢失，那些 `strdup` 的块再无法释放——**造成 `len` 次内存泄漏**。
- `closedir` 释放 `opendir` 分配的 `DIR` 结构体、内部 `dirent` 缓冲区，并关闭底层 fd。漏掉它不仅泄漏堆内存，还泄漏**文件描述符**（进程 fd 有限，长期运行会 `EMFILE`）。

**错误路径的对称性检查**：

```c
if (init(&list) != 0) { perror("init"); return; }        // 此时 dir 尚未 closedir
while (...) {
    if (push(...) != 0) { perror("push"); return; }       // 此时已分配的内存尚未释放
}
```


**Valgrind 验证建议**：

```bash
gcc -Wall -Wextra -g -o myls myls.c
valgrind --leak-check=full --show-leak-kinds=all ./myls -alistrRk /path
```

关注输出中的 `definitely lost`（真泄漏）与 `indirectly lost`（结构体内部泄漏）。正常路径下应为 `All heap blocks were freed -- no leaks are possible`。

---

## 附录：源码全量库函数清单

下面按头文件分组，把 `myls.c` 中出现的库函数与宏逐一清点，补全其作用、原型、返回值与防坑要点，让源码里没有"只知其然"的函数。

### A.1 库函数逐项详解

#### `<stdio.h>` 组

**`int printf(const char *format, ...)`**
- 作用：变参格式化输出到 `stdout`，源码中出现约 20 处（抬头、字段、文件名、颜色码）。
- 返回值：成功返回实际写入的字符数；出错返回负值。
- 源码要点：`printf("%*lu ", max_inode, ino)` 中 `*` 表示"宽度由参数提供"；`%-*s` 的 `-` 是左对齐标志。
- 防坑：`%s` 要求参数是合法 C 字符串（这正是 `readlink` 必须补 `\0` 的连锁原因）；宽度参数为负时会被解释为 `-` 标志 + 正数宽度，源码的 `max_*` 均非负，安全。

**`void perror(const char *s)`**
- 作用：向 `stderr` 打印 `s: <errno 对应的错误描述>\n`，内部读 `errno` 并调用 `strerror`。
- 源码用法：`perror("opendir")`、`perror("push")`、`perror(full_path)`、`perror("lstat")`。
- 防坑：**必须在失败调用之后立即调用**——中间任何库函数都可能改写 `errno`，导致报出风马牛不相及的错误。源码在 `opendir`/`push`/`lstat` 失败后都是紧邻调用，正确。

#### `<dirent.h>` 组

**`DIR *opendir(const char *name)`**
- 作用：打开目录并返回目录流指针。glibc 内部执行 `open(name, O_RDONLY|O_DIRECTORY|O_CLOEXEC)` 拿到 fd，再 `malloc` 一个 `struct __dirstream` 管理缓冲区。
- 返回值：成功返回 `DIR*`；失败返回 `NULL` 并设 `errno`（`ENOENT` 不存在 / `EACCES` 无权限 / `ENOTDIR` 不是目录）。
- 源码防坑：每个成功的 `opendir` 必须配对 `closedir`；源码每次 `do_ls` 都配对，正确。

**`struct dirent *readdir(DIR *dirp)`**
- 作用：从目录流读下一条目录项。glibc 内部以 `getdents64` 系统调用**批量**填充缓冲，`readdir` 只负责解析一条记录并推进游标。
- 返回值：成功返回指向 `DIR` 内部缓冲的指针；到达目录末尾返回 `NULL`；出错同样返回 `NULL` 并设 `errno`。
- 防坑三连：① 返回指针指向共享缓冲，下次调用即覆盖 → 必须 `strdup`（§1.3）；② **"结束"与"出错"的返回都是 `NULL`**，严谨做法是在调用前 `errno = 0`、返回后检查 `errno`——源码未做此区分，读取错误会被静默当作正常结束（见 A.2）；③ `readdir` 不保证任何顺序，排序完全依赖后续 `qsort`。

**`int closedir(DIR *dirp)`**
- 作用：关闭目录流，释放 glibc 内部缓冲并 `close(fd)`。成功返回 `0`，失败 `-1`。
- 防坑：重复 `closedir` 同一指针是 use-after-free；漏掉则泄漏 fd 与堆缓冲（§5.3）。

#### `<string.h>` 组

**`char *strcpy(char *dest, const char *src)`**
- 作用：把 `src`（含 `\0`）逐字节复制到 `dest`。
- 源码用法：`strcpy(g_current_path, path)`。
- 防坑：**完全没有长度检查**，是缓冲区溢出的经典源头。`path` 来自 `argv`，用户可传入超长路径直接写穿 4096 字节的全局数组 `g_current_path`。建议改为 `snprintf(g_current_path, sizeof g_current_path, "%s", path)`。

**`size_t strlen(const char *s)`**
- 作用：返回字符串的**字节数**（不含 `\0`）。
- 源码用法：`get_display_width` 中 `size_t len = strlen(str)` 作为循环边界。
- 防坑：它只数字节、不数显示列数——一个汉字占 3 字节但 2 列，这正是必须引入 `mbrtowc + wcwidth` 的根本原因（§3.4、§3.5）。

**`void *memcpy(void *dest, const void *src, size_t n)`**
- 作用：精确复制 `n` 字节，不扫描 `\0`。
- 源码用法：`turn_power` 中 `memcpy(&s[1 + i*3], "rwx", 3)`。
- 防坑：源与目标重叠是未定义行为（应改用 `memmove`）；此处源是字符串常量、目标是静态数组，无重叠，安全。定长 3 字节比 `strcpy` 少一次尾部扫描。

**`char *strdup(const char *s)`**
- 作用：等价于 `malloc(strlen(s)+1)` + `memcpy`，返回独立堆副本。
- 声明位置：`<string.h>`，属 POSIX 而非 C 标准，需 `_XOPEN_SOURCE`（§二开头）。
- 防坑：失败返回 `NULL`，源码在 `push` 中检查；每个 `strdup` 必须配对 `free`。

**`int strcmp(const char *s1, const char *s2)`**
- 作用：按 `unsigned char` 逐字节字典序比较，返回 `<0 / 0 / >0`。
- 源码用法：`cmpname` 排序、`-R` 分支排除 `.` 与 `..`。
- 防坑：它是**非 locale 感知**的（对应 locale 感知版本是 `strcoll`）。正文 §1.4 注释里提到的 `-r` 顺序差异，根源正是 `strcmp` 与 `strcoll` 的排序规则不同。

#### `<stdlib.h>` 组

**`void *malloc(size_t size)` / `void free(void *ptr)`**
- 作用：堆内存分配与释放。`malloc` 返回**未初始化**内存，失败返回 `NULL`。
- 源码用法：`init` 中 `malloc(cap * sizeof(char *))`；`do_ls` 收尾逐个 `free`。
- 防坑：`free(NULL)` 是安全的空操作；`double free` / `use-after-free` 是 Valgrind 的主要报错源；释放顺序见 §5.3。

**`void qsort(void *base, size_t nmemb, size_t size, int (*compar)(const void *, const void *))`**
- 作用：比较器驱动的通用排序。glibc 实现是"小数组插入排序 + 大数组快排/归并"的混合策略。
- 参数要点：`size` 传 `sizeof(char *)`，因为数组元素是 `char *`；比较器收到的是**元素地址**，对 `char *` 数组即 `char **`，所以必须 `*(const char **)a` 解引用（§1.4）。
- 防坑：比较器必须满足传递性、且对"相等"元素返回 `0`，否则行为未定义。`cmptime` 返回 `y.st_mtime - x.st_mtime`（`time_t` 差值）再隐式转 `int`，极端时间差下有截断风险，可改为三路比较（见 A.2）。

#### `<time.h>` 组

**`struct tm *localtime(const time_t *timep)`**
- 作用：把 epoch 秒数按**本地时区**转换为 `struct tm`（年/月/日/时/分/秒/周几/夏令时标志）。
- 源码用法：`struct tm *time_first = localtime(&file_all.st_mtime);`
- 防坑（重要）：它返回指向**函数内部静态缓冲区**的指针，**非线程安全**，下一次调用会覆盖——与 `getpwuid` 的静态内存陷阱同类。源码在同一轮循环里立即交给 `strftime` 消费，用法正确；多线程场景应改用 `localtime_r`。

**`size_t strftime(char *s, size_t max, const char *format, const struct tm *tm)`**
- 作用：按 `format` 把 `struct tm` 格式化进 `s`，最多写 `max` 字节（含 `\0`）。
- 返回值：成功写入的字节数（不含 `\0`）；**缓冲区不足时返回 `0` 且内容未定义**。
- 源码用法：`strftime(readable_time, sizeof(readable_time), "%m月 %d %H:%M", time_first)`。
- 防坑：格式串里的中文字面量依赖当前 locale 的多字节编码，这又是一条 `setlocale` 的前置依赖链。

#### 宏与错误码

- **`S_ISDIR/S_ISLNK/S_ISREG(m)`**：位掩码原理见 §2.2。
- **`S_IXUSR`**：值为 `0100`（八进制），测试属主执行位。§4.3 已指出源码仅用此位的局限（GNU `ls` 用 `S_IXUSR || S_IXGRP || S_IXOTH`）。
- **`errno` 与 `EILSEQ`/`ENOTTY`/`EINVAL`/`ENOENT`/`EACCES`**：`errno` 是线程局部 `int`，**仅当函数返回错误时才有效**。各码对应：`EILSEQ`（`mbrtowc` 非法序列）、`ENOTTY`（`ioctl` 目标非终端）、`EINVAL`（`readlink` 目标非链接）、`ENOENT`（`stat` 断链 / 路径不存在）、`EACCES`（权限不足）。

### A.2 工程加固建议

1. **`readdir` 未区分"结束"与"出错"**：调用前应先 `errno = 0`，返回 `NULL` 后检查 `errno`；当前实现在读取错误时会静默当作正常结束。
2. **`strcpy` 无边界检查**：`strcpy(g_current_path, path)` 对超长 `argv` 存在全局缓冲区溢出风险（详见 A.1）。
3. **`cmptime` 差值截断**：`y.st_mtime - x.st_mtime` 是 `time_t`，作为 `int` 返回可能溢出；极端时间差下排序不确定，应改为 `return (y.st_mtime > x.st_mtime) - (y.st_mtime < x.st_mtime);` 这类三路比较。
4. **错误路径资源泄漏**：§5.3 已指出 `init`/`push` 失败时未 `closedir`、未释放已部分分配的 `list`。