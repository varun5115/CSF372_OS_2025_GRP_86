#include <stdio.h>
#include <syscall.h>

int
main (int argc, char **argv)
{
  // Check if no arguments provided
  if (argc == 1)
    {
      printf ("usage: touch <file>\n");
      return 1;
    }

  // Validate first file creation
  if (!create (argv[1], 0))
    {
      printf ("touch: could not create file %s\n", argv[1]);
      return 1;
    }
  
  // Create all specified files
  for (int k = 1; k < argc; k++)
    {
      create (argv[k], 0);
      printf ("%s: created\n", argv[k]);
    }
  
  return 0;
}
