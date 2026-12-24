#include "kernel/types.h"
#include "kernel/stat.h"
#include "user/user.h"

#define NCHILD 3

static volatile int sink;

static void
work(int base)
{
  int i, j;

  for (i = 0; i < base; i++) {
    for (j = 0; j < 100000; j++)
      sink = sink + 1;
  }
}

int
main(int argc, char *argv[])
{
  int base = 100;
  int i, pid;

  if (argc >= 2)
    base = atoi(argv[1]);
  if (base < 1 || base > 10000) {
    printf("usage: mlfqtest [base]\n");
    exit(1);
  }

  printf("mlfqtest base=%d children=%d pid=%d\n", base, NCHILD, getpid());

  for (i = 0; i < NCHILD; i++) {
    pid = fork();
    if (pid < 0) {
      printf("mlfqtest: fork failed\n");
      exit(1);
    }
    if (pid == 0) {
      work(base);
      printf("mlfqtest child pid=%d done\n", getpid());
      exit(0);
    }
  }

  for (i = 0; i < NCHILD; i++)
    wait(0);

  printf("mlfqtest parent done\n");
  exit(0);
}
