#include <stdio.h>
#include <syscall.h>

int main(int argc, char **argv)
{
    int m;
    if (argc == 1) return EXIT_SUCCESS;
    
    for (m = 1; m < argc; m++) 
    {
        for (int n = 0; argv[m][n] != '\0'; n++) 
        {
            if (argv[m][n] == '"' || argv[m][n] == '\'') continue;
            printf("%c", argv[m][n]);
        }
        printf(" ");
    }
    
    printf("\n");

    return EXIT_SUCCESS;
}
