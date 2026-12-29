/* salary.c - Employee Salary Processing System
 * Usage: ./salary [-d seconds] employee_file report_file
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#define MAX_EMP 50
#define FILE_MAX 4096
struct employee {
    int id;
    char name[24];
    double basic, gross, deduction, net;
};
struct shared_data {
    int count;
    struct employee emp[MAX_EMP];
};
static volatile sig_atomic_t stop_signal = 0;
static int shmid = -1;
static struct shared_data *shm = NULL;
/* Signal handler: only records which signal arrived */
static void on_signal(int signo)
{
    stop_signal = signo;
}
/* Detach and remove the shared memory segment */
static void cleanup(void)
{
    if (shm != NULL && shmdt(shm) == -1)
        perror("shmdt");
    if (shmid != -1 && shmctl(shmid, IPC_RMID, NULL) == -1)
        perror("shmctl");
    shm = NULL;
    shmid = -1;
}
static void die(const char *what)
{
    perror(what);
    cleanup();
    exit(EXIT_FAILURE);
}
/* Write the whole string, continuing after partial writes */
static void write_text(int fd, const char *text)
{
    size_t len = strlen(text);
    while (len > 0) {
        ssize_t n = write(fd, text, len);
        if (n == -1) {
            if (errno == EINTR)
                continue;
            die("write");
        }
        text += n;
        len -= (size_t)n;
    }
}
/* Read "ID Name BasicPay" lines from the file into shared memory */
static void load_employees(const char *path)
{
    char buf[FILE_MAX + 1], *line, *next;
    size_t used = 0;
    ssize_t n;
    int fd, lineno = 0, i;
    if ((fd = open(path, O_RDONLY)) == -1)
        die(path);
    while ((n = read(fd, buf + used, FILE_MAX - used)) > 0)
        used += (size_t)n;
    if (n == -1)
        die("read");
    close(fd);
    if (used == FILE_MAX) {
        fprintf(stderr, "Error: input file is too large\n");
        cleanup();
        exit(EXIT_FAILURE);
    }
    buf[used] = '\0';
    for (line = buf; *line != '\0'; line = next) {
        struct employee e;
        char extra;
        next = strchr(line, '\n');
        if (next != NULL)
             *next++ = '\0';
        else
             next = line + strlen(line);
        lineno++;
        if (line[strspn(line, " \t\r")] == '\0')
             continue;                       /* blank line */
        memset(&e, 0, sizeof(e));
        if (sscanf(line, "%d %23s %lf %c", &e.id, e.name, &e.basic,
                    &extra) != 3 || e.id <= 0 ||
             !(e.basic > 0 && e.basic <= 10000000)) {
             fprintf(stderr, "Line %d skipped: invalid record\n", lineno);
             continue;
        }
        for (i = 0; i < shm->count && shm->emp[i].id != e.id; i++)
             ;
         if (i < shm->count) {
             fprintf(stderr, "Line %d skipped: duplicate ID %d\n",
                     lineno, e.id);
             continue;
         }
         if (shm->count == MAX_EMP) {
             fprintf(stderr, "Only the first %d records used\n", MAX_EMP);
             break;
         }
         shm->emp[shm->count++] = e;
    }
}
/* Child: gross = basic + HRA(20%) + DA(10%)
  * deduction = PF (12% of basic) + tax on gross */
static void calculate(void)
{
     int i;
     for (i = 0; i < shm->count; i++) {
         struct employee *e = &shm->emp[i];
         double rate;
         e->gross = e->basic * 1.30;
         rate = e->gross > 50000 ? 0.10 : e->gross > 30000 ? 0.05 : 0.0;
         e->deduction = e->basic * 0.12 + e->gross * rate;
         e->net = e->gross - e->deduction;
     }
}
/* Parent: store the results in the salary report and show them */
static void save_report(const char *path)
{
    char line[160];
    double total = 0;
    int i, fd;
    if ((fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644)) == -1)
        die(path);
    snprintf(line, sizeof(line), "%-5s %-10s %10s %10s %10s %10s\n",
             "ID", "Name", "Basic", "Gross", "Deduction", "Net");
    write_text(fd, line);
    write_text(STDOUT_FILENO, line);
    for (i = 0; i < shm->count; i++) {
        const struct employee *e = &shm->emp[i];
        snprintf(line, sizeof(line),
                 "%-5d %-10s %10.2f %10.2f %10.2f %10.2f\n", e->id,
                 e->name, e->basic, e->gross, e->deduction, e->net);
        write_text(fd, line);
        write_text(STDOUT_FILENO, line);
        total += e->net;
    }
    snprintf(line, sizeof(line), "Employees: %d Total net salary: %.2f\n",
             shm->count, total);
    write_text(fd, line);
    write_text(STDOUT_FILENO, line);
    if (close(fd) == -1)
        die("close");
}
int main(int argc, char *argv[])
{
    struct sigaction sa;
    int pfd[2], opt, delay = 0, done = 0, status;
    pid_t pid;
    ssize_t n;
    while ((opt = getopt(argc, argv, "d:")) != -1) {
         if (opt != 'd')
             goto usage;
         delay = atoi(optarg);
    }
    if (argc - optind != 2 || delay < 0 || delay > 60)
        goto usage;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;          /* no SA_RESTART: read() returns */
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGINT, &sa, NULL) == -1 ||
        sigaction(SIGTERM, &sa, NULL) == -1)
        die("sigaction");
    shmid = shmget(IPC_PRIVATE, sizeof(struct shared_data), IPC_CREAT | 0600);
    if (shmid == -1)
        die("shmget");
    shm = shmat(shmid, NULL, 0);
    if (shm == (void *)-1) {
        shm = NULL;
        die("shmat");
    }
    shm->count = 0;
    load_employees(argv[optind]);
    if (shm->count == 0) {
        fprintf(stderr, "Error: no valid employee records\n");
        cleanup();
        return EXIT_FAILURE;
    }
    if (pipe(pfd) == -1)
        die("pipe");
    if ((pid = fork()) == -1)
        die("fork");
    if (pid == 0) {                     /* child process */
        signal(SIGINT, SIG_DFL);
        signal(SIGTERM, SIG_DFL);
        close(pfd[0]);
        printf("Child %d: calculating %d salaries\n", (int)getpid(),
               shm->count);
        fflush(stdout);
        if (delay > 0)
            sleep((unsigned)delay);     /* time to test signals */
        calculate();
        done = shm->count;
        if (write(pfd[1], &done, sizeof(done)) != sizeof(done))
            _exit(EXIT_FAILURE);
        shmdt(shm);
        _exit(EXIT_SUCCESS);
    }
    close(pfd[1]);
    printf("Parent %d: waiting for child %d\n", (int)getpid(), (int)pid);
    fflush(stdout);
    do {
         n = read(pfd[0], &done, sizeof(done));
    } while (n == -1 && errno == EINTR && !stop_signal);
    close(pfd[0]);
    if (stop_signal)
        kill(pid, SIGTERM);
    while (waitpid(pid, &status, 0) == -1)
        if (errno != EINTR)
            die("waitpid");
    if (stop_signal) {
         printf("\nSignal %d received: removing shared memory and exiting\n",
                (int)stop_signal);
         cleanup();
         return EXIT_FAILURE;
     }
     if (n != sizeof(done) || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
         fprintf(stderr, "Error: child did not finish the calculation\n");
         cleanup();
         return EXIT_FAILURE;
     }
     save_report(argv[optind + 1]);
     printf("Report saved in %s\n", argv[optind + 1]);
     cleanup();
     return EXIT_SUCCESS;
usage:
    fprintf(stderr, "Usage: %s [-d seconds] employee_file report_file\n",
            argv[0]);
    return EXIT_FAILURE;
}
