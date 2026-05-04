#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/mman.h>
#include <string.h>
#include <sys/time.h>

#define PAGE_SIZE 4096

int main(int argc, char *argv[])
{
    struct timeval before, after;
    double b_us, a_us, spent_us;

    if (argc != 2) {
        fprintf(stderr, "Usage: %s <number_of_chunks>\n", argv[0]);
        exit(1);
    }

    int num_chunks = atoi(argv[1]);
    size_t chunk_size = 2 * 1024 * 1024;
    size_t total_size = num_chunks * chunk_size;
    // chunk_size / PAGE_SIZE = 512

    // Allocate memory
    void *addr = mmap(NULL, total_size, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
    if (addr == MAP_FAILED) {
        perror("mmap");
        exit(1);
    }

    gettimeofday(&before, NULL);
    // Touch all 512 chunks of 4KB pages
    for (int i = 0; i < num_chunks; i++) {
        char *chunk_start = (char *)addr + i * chunk_size;

        for (size_t j = 0; j < chunk_size / PAGE_SIZE; j++) {
            *(chunk_start + j * PAGE_SIZE) = 'X';
        }
    }
    gettimeofday(&after, NULL);
    b_us = (double)before.tv_sec * 1000000 + (double)before.tv_usec;
    a_us = (double)after.tv_sec * 1000000 + (double)after.tv_usec;
    spent_us = (a_us - b_us);
    printf("time taken for demand-paging: %0.01f\n",spent_us);
    int pause;
    if (scanf("pause %d\n", &pause) != 1) {
        /* No "pause N" provided; proceed straight to fragmentation. */
        pause = 0;
    }
    (void)pause;
    printf("allocated, now fragmenting\n");
    // Free all but two chunk

    gettimeofday(&before, NULL);
    for (int i = 0; i < num_chunks; i++) {
        char *chunk_start = (char *)addr + i * chunk_size;
        for (int j = 0; j < 512; j++) {
            if (j == 1 || j == 256)
                continue;

            void *page_addr = chunk_start + j * PAGE_SIZE;
            if (munmap(page_addr, PAGE_SIZE)) {
                perror("munmap");
                exit(1);
            }
        }
    }
    gettimeofday(&after, NULL);
    b_us = (double)before.tv_sec * 1000000 + (double)before.tv_usec;
    a_us = (double)after.tv_sec * 1000000 + (double)after.tv_usec;
    spent_us = (a_us - b_us);
    printf("time taken for unmap: %0.01f\n",spent_us);
    printf("memory fragmented\n");
    while(1);

    return 0;
}
