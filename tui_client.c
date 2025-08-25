// tui_client.c — çift panelli ncurses TUI + basit TCP istemci
// PROTOKOL (örnek):
//  LIST\n -> satırlar: "D\tname" / "F\tname", boş satırla biter
//  PWD\n  -> "/path\n"
//  CWD <path>\n -> "OK\n" | "ERR\n"
//  MKDIR <name>\n, RM <name>\n, REN <old>\t<new>\n -> "OK\n"/"ERR\n"
//  GET <path>\n -> "OK\n<size>\n<raw-bytes>" || "ERR\n"
//  PUT <name>\n<size>\n<raw-bytes> -> "OK\n"/"ERR\n"

#define _XOPEN_SOURCE 700
#include <ncurses.h>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <stdio.h>
#include <limits.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <netinet/tcp.h>
#include <sys/time.h>

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif
#define PATH_BUF (PATH_MAX*2)

static int join2(char *dst, size_t cap, const char *a, const char *b) {
    int n = snprintf(dst, cap, "%s/%s", a, b);
    return (n < 0 || (size_t)n >= cap) ? -1 : 0;
}

typedef struct { int is_dir; char name[PATH_MAX]; } LItem;
typedef struct { int is_dir; char name[PATH_MAX]; } RItem;

static int sockfd = -1;

// -------- net helpers --------
static int net_send_all(const void *buf, size_t len) {
    const char *p = (const char*)buf;
    while (len) {
        ssize_t n = send(sockfd, p, len, 0);
        if (n <= 0) return -1;
        p += n; len -= (size_t)n;
    }
    return 0;
}

// daha iri alımla satır okuma
static int net_recv_line(char *out, size_t cap) {
    size_t i = 0;
    while (i + 1 < cap) {
        char buf[1024];
        ssize_t n = recv(sockfd, buf, sizeof buf, 0);
        if (n <= 0) return -1; // timeout/bağlantı kapandı
        for (ssize_t k = 0; k < n; k++) {
            if (buf[k] == '\n') { out[i] = 0; return 0; }
            if (i + 1 < cap) out[i++] = buf[k];
        }
    }
    out[i] = 0;
    return 0;
}

static int net_connect_host(const char *ip, int port) {
    sockfd = socket(AF_INET, SOCK_STREAM, 0);
    if (sockfd < 0) return -1;
    struct sockaddr_in sa; memset(&sa,0,sizeof sa);
    sa.sin_family = AF_INET; sa.sin_port = htons(port);
    if (inet_pton(AF_INET, ip, &sa.sin_addr) != 1) return -1;
    if (connect(sockfd, (struct sockaddr*)&sa, sizeof sa) != 0) return -1;

    // zaman aşımı + Nagle kapatma
    struct timeval tv = { .tv_sec = 3, .tv_usec = 0 };
    setsockopt(sockfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(sockfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    int one = 1;
    setsockopt(sockfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    return 0;
}

// -------- remote fs API --------
static int remote_pwd(char *buf, size_t cap) {
    const char *cmd = "PWD\n";
    if (net_send_all(cmd, strlen(cmd)) != 0) return -1;
    if (net_recv_line(buf, cap) != 0) return -1;
    return 0;
}

static int remote_list(RItem **out, int *count) {
    const char *cmd = "LIST\n";
    if (net_send_all(cmd, strlen(cmd)) != 0) return -1;

    char line[PATH_MAX+8];
    if (net_recv_line(line, sizeof line) != 0) return -1;

    int expect_items = 1;
    int has_header = 0;
    if (!strcmp(line, "OK")) { has_header = 1; }
    else {
        // ilk satır bir öğe olabilir
    }

    RItem *arr = NULL; int cap = 0, n = 0;
    if (!has_header) {
        arr = malloc(64 * sizeof *arr); cap = 64;
        while (1) {
            if (line[0] == 0) break;
            if (n == cap) { cap *= 2; arr = realloc(arr, cap*sizeof*arr); if(!arr) return -1; }
            arr[n].is_dir = (line[0]=='D');
            char *tab = strchr(line, '\t');
            strncpy(arr[n].name, tab?tab+1:line+2, PATH_MAX-1);
            arr[n].name[PATH_MAX-1]=0;
            n++;
            if (net_recv_line(line, sizeof line) != 0) { expect_items=0; break; }
        }
    } else {
        arr = malloc(64 * sizeof *arr); cap = 64;
        while (1) {
            if (net_recv_line(line, sizeof line) != 0) { expect_items=0; break; }
            if (line[0] == 0) break;
            if (n == cap) { cap *= 2; arr = realloc(arr, cap*sizeof*arr); if(!arr) return -1; }
            arr[n].is_dir = (line[0]=='D');
            char *tab = strchr(line, '\t');
            strncpy(arr[n].name, tab?tab+1:line+2, PATH_MAX-1);
            arr[n].name[PATH_MAX-1]=0;
            n++;
        }
    }
    if (!expect_items && n==0) { free(arr); return -1; }
    *out = arr; *count = n;
    return 0;
}

static int remote_cwd(const char *path) {
    char cmd[PATH_BUF];
    if (snprintf(cmd, sizeof cmd, "CWD %s\n", path) < 0) return -1;
    if (net_send_all(cmd, strlen(cmd)) != 0) return -1;
    char line[64]; if (net_recv_line(line, sizeof line)!=0) return -1;
    return strcmp(line,"OK")==0 ? 0 : -1;
}

static int remote_mkdir(const char *name) {
    char cmd[PATH_BUF];
    if (snprintf(cmd, sizeof cmd, "MKDIR %s\n", name) < 0) return -1;
    if (net_send_all(cmd, strlen(cmd)) != 0) return -1;
    char line[64]; if (net_recv_line(line,sizeof line)!=0) return -1;
    return strcmp(line,"OK")==0 ? 0 : -1;
}

static int remote_rm(const char *name) {
    char cmd[PATH_BUF];
    if (snprintf(cmd, sizeof cmd, "RM %s\n", name) < 0) return -1;
    if (net_send_all(cmd, strlen(cmd)) != 0) return -1;
    char line[64]; if (net_recv_line(line,sizeof line)!=0) return -1;
    return strcmp(line,"OK")==0 ? 0 : -1;
}

static int remote_ren(const char *oldn, const char *newn) {
    char cmd[PATH_BUF];
    if (snprintf(cmd, sizeof cmd, "REN %s\t%s\n", oldn, newn) < 0) return -1;
    if (net_send_all(cmd, strlen(cmd)) != 0) return -1;
    char line[64]; if (net_recv_line(line,sizeof line)!=0) return -1;
    return strcmp(line,"OK")==0 ? 0 : -1;
}

static int remote_get(const char *remote_name, const char *local_path) {
    char cmd[PATH_BUF];
    if (snprintf(cmd, sizeof cmd, "GET %s\n", remote_name) < 0) return -1;
    if (net_send_all(cmd, strlen(cmd)) != 0) return -1;

    char line[64];
    if (net_recv_line(line, sizeof line)!=0) return -1;
    if (strcmp(line,"OK")!=0) return -1;
    if (net_recv_line(line, sizeof line)!=0) return -1;
    long long sz = atoll(line);
    int fd = open(local_path, O_CREAT|O_TRUNC|O_WRONLY, 0644);
    if (fd<0) return -1;

    char buf[8192];
    long long left = sz;
    while (left>0) {
        ssize_t n = recv(sockfd, buf, (left > (long long)sizeof buf) ? sizeof buf : (size_t)left, 0);
        if (n<=0) { close(fd); return -1; }
        if (write(fd, buf, n) != n) { close(fd); return -1; }
        left -= n;
    }
    close(fd);
    return 0;
}

static int remote_put(const char *local_path, const char *remote_name) {
    int fd = open(local_path, O_RDONLY);
    if (fd<0) return -1;
    struct stat st; if (fstat(fd,&st)!=0) { close(fd); return -1; }
    char head[PATH_BUF];
    int m = snprintf(head, sizeof head, "PUT %s\n%lld\n", remote_name, (long long)st.st_size);
    if (m < 0 || (size_t)m >= sizeof head) { close(fd); return -1; }
    if (net_send_all(head, (size_t)m) != 0) { close(fd); return -1; }
    char buf[8192];
    ssize_t n;
    while ((n = read(fd, buf, sizeof buf)) > 0) {
        if (net_send_all(buf, (size_t)n) != 0) { close(fd); return -1; }
    }
    close(fd);
    char line[64]; if (net_recv_line(line,sizeof line)!=0) return -1;
    return strcmp(line,"OK")==0 ? 0 : -1;
}

// -------- local fs --------
static int local_list(const char *path, LItem **out, int *count) {
    DIR *d = opendir(path);
    if (!d) return -1;
    LItem *arr = NULL; int cap=0, n=0;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name,".") || !strcmp(e->d_name,"..")) continue;
        if (n==cap) { cap = cap?cap*2:64; arr = realloc(arr, cap*sizeof*arr); if(!arr){closedir(d);return -1;} }
        snprintf(arr[n].name, PATH_MAX, "%s", e->d_name);
        char full[PATH_BUF];
        arr[n].is_dir = 0;
        if (join2(full, sizeof full, path, e->d_name)==0) {
            struct stat st; if (stat(full,&st)==0 && S_ISDIR(st.st_mode)) arr[n].is_dir = 1;
        }
        n++;
    }
    closedir(d);
    *out = arr; *count = n;
    return 0;
}

// -------- UI --------
typedef struct {
    WINDOW *box;
    WINDOW *listw;
    int active;
    int cursor;
    int top;
    int count;
    int *selected;
} Panel;

static void draw_title(WINDOW *w, int cols, const char *left, const char *right) {
    mvwprintw(w, 0, 2, "[%s]", left);
    mvwprintw(w, 0, cols - (int)strlen(right) - 3, "[%s]", right);
}

static void draw_panel(Panel *p, int rows, int cols, const char **names, const int *is_dir) {
    werase(p->box); box(p->box, 0, 0);
    if (p->active) wattron(p->box, A_BOLD);
    mvwprintw(p->box, 0, 2, p->active ? "[ACTIVE]" : "[ ]");
    if (p->active) wattroff(p->box, A_BOLD);
    wrefresh(p->box);

    werase(p->listw);
    int vis = rows-2;
    for (int i=0; i<vis && p->top+i < p->count; i++) {
        int idx = p->top + i;
        if (idx == p->cursor) wattron(p->listw, A_REVERSE);
        if (is_dir[idx]) wattron(p->listw, A_BOLD);
        if (p->selected && p->selected[idx]) waddstr(p->listw, "* ");
        else waddstr(p->listw, "  ");
        waddstr(p->listw, names[idx]);
        if (is_dir[idx]) wattroff(p->listw, A_BOLD);
        if (idx == p->cursor) wattroff(p->listw, A_REVERSE);
        waddch(p->listw, '\n');
    }
    wrefresh(p->listw);
}

static int confirm(const char *msg) {
    int rows, cols; getmaxyx(stdscr, rows, cols);
    WINDOW *w = newwin(5, cols-10, rows/2-2, 5);
    box(w,0,0);
    mvwprintw(w,1,2,"%s", msg);
    mvwprintw(w,3,2,"y=Yes, n=No");
    wrefresh(w);
    int ch; int ok=0;
    while ((ch=getch())) {
        if (ch=='y'||ch=='Y'){ ok=1; break; }
        if (ch=='n'||ch=='N'||ch==27){ break; }
    }
    delwin(w);
    return ok;
}

static void prompt_input(const char *title, char *buf, size_t cap) {
    echo(); curs_set(1);
    int rows, cols; getmaxyx(stdscr, rows, cols);
    WINDOW *w = newwin(3, cols-10, rows-4, 5);
    box(w,0,0); mvwprintw(w,0,2,"%s",title);
    mvwprintw(w,1,2,"> "); wrefresh(w);
    wgetnstr(w, buf, (int)cap-1);
    delwin(w);
    noecho(); curs_set(0);
}

// -------- state --------
static char local_cwd[PATH_MAX];
static char remote_cwd_buf[PATH_MAX];

static LItem *litems = NULL; static int ln = 0;
static RItem *ritems = NULL; static int rn = 0;
static const char **lnames = NULL; static int *ldirs = NULL;
static const char **rnames = NULL; static int *rdirs = NULL;

static void free_lists(void) {
    free(litems); litems=NULL; ln=0;
    free(ritems); ritems=NULL; rn=0;
    free(lnames); lnames=NULL; free(ldirs); ldirs=NULL;
    free(rnames); rnames=NULL; free(rdirs); rdirs=NULL;
}

static int refresh_lists(void) {
    free_lists();
    if (local_list(local_cwd, &litems, &ln)!=0) return -1;
    lnames = malloc(ln * sizeof *lnames); ldirs = malloc(ln * sizeof *ldirs);
    for (int i=0;i<ln;i++){ lnames[i]=litems[i].name; ldirs[i]=litems[i].is_dir; }
    if (remote_pwd(remote_cwd_buf, sizeof remote_cwd_buf)!=0) return -1;
    if (remote_list(&ritems, &rn)!=0) return -1;
    rnames = malloc(rn * sizeof *rnames); rdirs = malloc(rn * sizeof *rdirs);
    for (int i=0;i<rn;i++){ rnames[i]=ritems[i].name; rdirs[i]=ritems[i].is_dir; }
    return 0;
}

typedef struct {
    WINDOW *box;
    WINDOW *listw;
    int active;
    int cursor;
    int top;
    int count;
    int *selected;
} Panel_;

int main(int argc, char **argv) {
    if (argc<3) { fprintf(stderr,"Usage: %s <server-ip> <port>\n", argv[0]); return 1; }
    if (net_connect_host(argv[1], atoi(argv[2]))!=0) { fprintf(stderr,"connect fail\n"); return 1; }
    if (!getcwd(local_cwd, sizeof local_cwd)) strcpy(local_cwd,".");

    initscr(); noecho(); cbreak(); keypad(stdscr,1); curs_set(0);

    int rows, cols; getmaxyx(stdscr, rows, cols);
    int mid = cols/2;

    Panel L={0}, R={0};
    L.box = newwin(rows-2, mid-1, 1, 0);
    L.listw = newwin(rows-4, mid-3, 2, 1);
    R.box = newwin(rows-2, cols-mid-1, 1, mid);
    R.listw = newwin(rows-4, cols-mid-3, 2, mid+1);
    L.active=1; R.active=0; L.cursor=R.cursor=L.top=R.top=0;

    if (refresh_lists()!=0) { endwin(); fprintf(stderr,"initial list failed\n"); return 1; }

    L.count = ln; R.count = rn;
    L.selected = calloc(ln, sizeof(int));
    R.selected = calloc(rn, sizeof(int));

    while (1) {
        erase();
        draw_title(stdscr, cols, local_cwd, remote_cwd_buf);
        mvprintw(rows-1, 1, "[Tab]Panel  [Space]Sec  [Enter]Open  [Backspace]Up  [F5]Upload  [F6]Download  [Del]Sil  [F7]mkdir  [F2]ren  [F8]yenile  [q]quit");
        refresh();

        draw_panel(&L, rows-2, mid-1, lnames, ldirs);
        draw_panel(&R, rows-2, cols-mid-1, rnames, rdirs);

        Panel *A = L.active ? &L : &R;
        const char **N = L.active ? lnames : rnames;
        int *D = L.active ? ldirs : rdirs;
        int ch = getch();
        if (ch=='q') break;
        if (ch=='\t') { L.active=!L.active; R.active=!R.active; continue; }
        if (ch==KEY_DOWN) { if (A->cursor+1 < A->count) { A->cursor++; if (A->cursor>=A->top+(rows-2-2)) A->top++; } }
        else if (ch==KEY_UP) { if (A->cursor>0){ A->cursor--; if (A->cursor<A->top) A->top--; if (A->top<0) A->top=0; } }
        else if (ch==' ') { if (A->count>0) A->selected[A->cursor] = !A->selected[A->cursor]; }
        else if (ch==KEY_BACKSPACE || ch==127) {
            if (L.active) {
                if (strcmp(local_cwd,"/")) {
                    char *slash = strrchr(local_cwd,'/');
                    if (slash && slash!=local_cwd) *slash=0; else strcpy(local_cwd,"/");
                    refresh_lists(); L.count=ln; R.count=rn; free(L.selected); L.selected=calloc(ln,sizeof(int));
                }
            } else {
                remote_cwd("..");
                refresh_lists(); L.count=ln; R.count=rn; free(R.selected); R.selected=calloc(rn,sizeof(int));
            }
        }
        else if (ch=='\n') {
            if (A->count==0) continue;
            const char *name = N[A->cursor];
            if (L.active) {
                if (D[A->cursor]) {
                    char tmp[PATH_BUF];
                    if (join2(tmp, sizeof tmp, local_cwd, name)==0) {
                        if (chdir(tmp)==0) { getcwd(local_cwd,sizeof local_cwd); }
                        refresh_lists(); L.count=ln; R.count=rn; free(L.selected); L.selected=calloc(ln,sizeof(int));
                    }
                }
            } else {
                if (D[A->cursor]) {
                    remote_cwd(name);
                    refresh_lists(); L.count=ln; R.count=rn; free(R.selected); R.selected=calloc(rn,sizeof(int));
                }
            }
        }
        else if (ch==KEY_F(8)) {
            refresh_lists(); L.count=ln; R.count=rn;
        }
        else if (ch==KEY_F(7)) {
            char nm[PATH_MAX]; nm[0]=0;
            prompt_input(L.active?"Yeni yerel klasör adı:":"Yeni uzak klasör adı:", nm, sizeof nm);
            if (nm[0]) {
                if (L.active) {
                    char dirp[PATH_BUF];
                    if (join2(dirp, sizeof dirp, local_cwd, nm)==0) mkdir(dirp, 0755);
                } else {
                    remote_mkdir(nm);
                }
                refresh_lists(); L.count=ln; R.count=rn;
            }
        }
        else if (ch==KEY_DC) {
            if (A->count==0) continue;
            const char *nm = N[A->cursor];
            if (!L.active && D[A->cursor]) { confirm("Uzak klasör silme desteklenmiyor."); continue; }
            char qmsg[PATH_MAX+64];
            snprintf(qmsg,sizeof qmsg,"Sil: %s ? Geri alınamaz.", nm);
            if (confirm(qmsg)) {
                if (L.active) {
                    char full[PATH_BUF];
                    if (join2(full, sizeof full, local_cwd, nm)==0) remove(full);
                } else {
                    remote_rm(nm);
                }
                refresh_lists(); L.count=ln; R.count=rn;
            }
        }
        else if (ch==KEY_F(2)) {
            if (A->count==0) continue;
            const char *oldn = N[A->cursor];
            char newn[PATH_MAX]; newn[0]=0;
            prompt_input("Yeni ad:", newn, sizeof newn);
            if (newn[0]) {
                if (L.active) {
                    char a[PATH_BUF], b[PATH_BUF];
                    if (join2(a, sizeof a, local_cwd, oldn)==0 &&
                        join2(b, sizeof b, local_cwd, newn)==0) {
                        rename(a,b);
                    }
                } else {
                    remote_ren(oldn, newn);
                }
                refresh_lists(); L.count=ln; R.count=rn;
            }
        }
        else if (ch==KEY_F(5)) {
            // Upload
            int any = 0;
            for (int i=0;i<ln;i++) if (L.selected[i] && !litems[i].is_dir) any=1;
            if (!any && ln>0 && !litems[L.cursor].is_dir) { L.selected[L.cursor]=1; any=1; }
            if (!any) continue;
            for (int i=0;i<ln;i++) if (L.selected[i] && !litems[i].is_dir) {
                char lp[PATH_BUF];
                if (join2(lp, sizeof lp, local_cwd, litems[i].name)==0)
                    remote_put(lp, litems[i].name); // aynı ad varsa üzerine yazar
                L.selected[i]=0;
            }
            refresh_lists(); L.count=ln; R.count=rn;
        }
        else if (ch==KEY_F(6)) {
            // Download
            int any = 0;
            for (int i=0;i<rn;i++) if (R.selected[i] && !ritems[i].is_dir) any=1;
            if (!any && rn>0 && !ritems[R.cursor].is_dir) { R.selected[R.cursor]=1; any=1; }
            if (!any) continue;
            for (int i=0;i<rn;i++) if (R.selected[i] && !ritems[i].is_dir) {
                char lp[PATH_BUF];
                if (join2(lp, sizeof lp, local_cwd, ritems[i].name)==0)
                    remote_get(ritems[i].name, lp); // aynı ad varsa üzerine yazar
                R.selected[i]=0;
            }
            refresh_lists(); L.count=ln; R.count=rn;
        }
    }

    endwin();
    free_lists();
    free(L.selected); free(R.selected);
    if (sockfd!=-1) close(sockfd);
    return 0;
}
