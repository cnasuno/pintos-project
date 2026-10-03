#include <stdio.h>
#include <stdlib.h>
#include <syscall.h>

int main (int argc, char *argv[])
{
  int num1, num2, num3, num4;

  if (argc != 5)
    {
      printf ("usage: %s [num1] [num2] [num3] [num4]\n", argv[0]);
      return EXIT_FAILURE;
    }

  num1 = atoi (argv[1]);
  num2 = atoi (argv[2]);
  num3 = atoi (argv[3]);
  num4 = atoi (argv[4]);
  printf ("%d %d\n", fibonacci (num1),
          max_of_four_int (num1, num2, num3, num4));
  return EXIT_SUCCESS;
}
