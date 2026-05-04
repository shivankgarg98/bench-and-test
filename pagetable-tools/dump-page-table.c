// taken from https://stackoverflow.com/questions/6284810/proc-pid-pagemaps-and-proc-pid-maps-linux/45500208#45500208

#define _XOPEN_SOURCE 700
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/types.h>
#include <unistd.h>
#include <linux/kernel-page-flags.h>

/*
 * /proc/<pid>/pagemap entry layout (kernel-stable ABI; see
 * Documentation/admin-guide/mm/pagemap.rst and fs/proc/task_mmu.c).
 */
#define PM_PFRAME_BITS  55
#define PM_PFRAME_MASK  ((1ULL << PM_PFRAME_BITS) - 1)
#define PM_SOFT_DIRTY   55
#define PM_FILE         61
#define PM_SWAP         62
#define PM_PRESENT      63

typedef struct {
    uint64_t pfn : 54;
    unsigned int soft_dirty : 1;
    unsigned int file_page : 1;
    unsigned int swapped : 1;
    unsigned int present : 1;
} PagemapEntry;

/* Parse the pagemap entry for the given virtual address.
 *
 * @param[out] entry      the parsed entry
 * @param[in]  pagemap_fd file descriptor to an open /proc/pid/pagemap file
 * @param[in]  vaddr      virtual address to get entry for
 * @return 0 for success, 1 for failure
 */
int pagemap_get_entry(uint64_t *pdata, int pagemap_fd, uintptr_t vaddr)
{
    size_t nread;
    ssize_t ret;
    uint64_t data;

    nread = 0;
    while (nread < sizeof(data)) {
        ret = pread(pagemap_fd, &data, sizeof(data),
                (vaddr / sysconf(_SC_PAGE_SIZE)) * sizeof(data) + nread);
        if (ret == 0) {
            return 1;
        } else if (ret < 0) {
            perror ("error in pread in pagemap_get_entry");
        }
        nread += ret;
    }
    *pdata = data;
    return 0;
}

uint64_t pageflags_get_entry(uint64_t *pData, int pageflags_fd, uint64_t pfn)
{
    uint64_t data;
    if (sizeof(data) != pread (pageflags_fd, &data, sizeof(data), pfn*sizeof(data))) {
        perror ("pageflags_get_entry");
        return 1;
    }
    *pData = data;
    return 0;
}

#if 0
/* Convert the given virtual address to physical using /proc/PID/pagemap.
 *
 * @param[out] paddr physical address
 * @param[in]  pid   process to convert for
 * @param[in] vaddr virtual address to get entry for
 * @return 0 for success, 1 for failure
 */
int virt_to_phys_user(uintptr_t *paddr, pid_t pid, uintptr_t vaddr)
{
    char pagemap_file[BUFSIZ];
    int pagemap_fd;

    snprintf(pagemap_file, sizeof(pagemap_file), "/proc/%ju/pagemap", (uintmax_t)pid);
    pagemap_fd = open(pagemap_file, O_RDONLY);
    if (pagemap_fd < 0) {
        return 1;
    }
    PagemapEntry entry;
    if (pagemap_get_entry(&entry, pagemap_fd, vaddr)) {
        return 1;
    }
    close(pagemap_fd);
    *paddr = (entry.pfn * sysconf(_SC_PAGE_SIZE)) + (vaddr % sysconf(_SC_PAGE_SIZE));
    return 0;
}
#endif

void printflags (int pflags)
{
    printf (",%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s",
            (pflags & (1<<KPF_COMPOUND_HEAD)) ? "COMPOUND_HEAD" :"",
            (pflags & (1<<KPF_COMPOUND_TAIL)) ? "COMPOUND_TAIL" :"",
            (pflags & (1<<KPF_HUGE)) ? "HUGE" :"",
            (pflags & (1<<KPF_THP)) ? "THP" :"",
            (pflags & (1<<KPF_LOCKED)) ? "LOCKED" :"",
            (pflags & (1<<KPF_ERROR)) ? "ERROR" :"",
            (pflags & (1<<KPF_REFERENCED)) ? "REFERENCED" :"",
            (pflags & (1<<KPF_UPTODATE)) ? "UPTODATE" :"",
            (pflags & (1<<KPF_DIRTY)) ? "DIRTY" :"",
            (pflags & (1<<KPF_LRU)) ? "LRU" :"",
            (pflags & (1<<KPF_ACTIVE)) ? "ACTIVE" :"",
            (pflags & (1<<KPF_SLAB)) ? "SLAB" :"",
            (pflags & (1<<KPF_WRITEBACK)) ? "WRITEBACK" :"",
            (pflags & (1<<KPF_RECLAIM)) ? "RECLAIM" :"",
            (pflags & (1<<KPF_BUDDY)) ? "BUDDY" :"",
            (pflags & (1<<KPF_MMAP)) ? "MMAP" : "noMMAP",
            (pflags & (1<<KPF_ANON)) ? "ANON" :"",
            (pflags & (1<<KPF_SWAPCACHE)) ? "SWAPCACHE" :"",
            (pflags & (1<<KPF_SWAPBACKED)) ? "SWAPBACKED" :"",
            (pflags & (1<<KPF_UNEVICTABLE)) ? "UNEVICTABLE" :"",
            (pflags & (1<<KPF_HWPOISON)) ? "HWPOISON" :"",
            (pflags & (1<<KPF_NOPAGE)) ? "NOPAGE" :"",
            (pflags & (1<<KPF_KSM)) ? "KSM" :"",
            "",//(pflags & (1<<KPF_OFFLINE)) ? "OFFLINE" :"",
            (pflags & (1<<KPF_ZERO_PAGE)) ? "ZERO_PAGE" :"",
            (pflags & (1<<KPF_IDLE)) ? "IDLE" :"",
            ""//(pflags & (1<<KPF_PGTABLE)) ? "PGTABLE" :""
            );

}

int main(int argc, char **argv)
{
    char buffer[BUFSIZ];
    char maps_file[BUFSIZ];
    char pagemap_file[BUFSIZ];
    char ptdump_file[BUFSIZ];
    int maps_fd;
    int offset = 0;
    int pagemap_fd;
    int pageflags_fd;
    int ptdump_fd;
    
    pid_t pid;
    int opt, verbose=0;
    char *outfilepath = NULL;
    while ((opt = getopt(argc, argv, "p:v")) != -1)
    {
        switch (opt)
        {
            case 'p':
                outfilepath=optarg;
                break; 			
            case 'v':
                verbose = 1;
                break;
            default:
                printf("Error: opt=%d\n", opt);
                printf("Usage: %s pid\n", argv[0]);
                return EXIT_FAILURE;
        }
    }

    if (optind >= argc) {
        printf("Error: optind=%d\n", optind);
        printf("Usage: %s pid\n", argv[0]);
        return EXIT_FAILURE;
    }
    pid = strtoull(argv[optind], NULL, 0);
    snprintf(maps_file, sizeof(maps_file), "/proc/%ju/maps", (uintmax_t)pid);
    snprintf(pagemap_file, sizeof(pagemap_file), "/proc/%ju/pagemap", (uintmax_t)pid);
    if(outfilepath){
        snprintf(ptdump_file, sizeof(ptdump_file), "%s/ptdump-%ju.bin", outfilepath, (uintmax_t)pid);
    }else{
        snprintf(ptdump_file, sizeof(ptdump_file), "ptdump-%ju.bin", (uintmax_t)pid);
    }
    maps_fd = open(maps_file, O_RDONLY);
    if (maps_fd < 0) {
        perror("open maps");
        return EXIT_FAILURE;
    }
    pagemap_fd = open(pagemap_file, O_RDONLY);
    if (pagemap_fd < 0) {
        perror("open pagemap");
        return EXIT_FAILURE;
    }
    pageflags_fd = open("/proc/kpageflags", O_RDONLY);
    if (pageflags_fd < 0) {
        perror("open kpageflags");
        return EXIT_FAILURE;
    }
    if (verbose) {
        printf("addr,pfn,soft-dirty,file/shared,swapped,present,library,flags");
        printflags(0xffffffff);
        printf("\n");
    }
    ptdump_fd = open (ptdump_file, O_CREAT | O_WRONLY, S_IRUSR | S_IRGRP | S_IROTH);
    if (ptdump_fd < 0) {
        perror("open ptdump_file");
        return EXIT_FAILURE;
    }
    for (;;) {
        ssize_t length = read(maps_fd, buffer + offset, sizeof buffer - offset);
        if (length < 0) {
            perror ("error reading maps");
        } else if (length == 0) {
            printf ("reached end of file\n");
            break;
        }
        length += offset;
        for (size_t i = offset; i < (size_t)length; i++) {
            uintptr_t low = 0, high = 0;
            if (buffer[i] == '\n' && i) {
                const char *lib_name;
                size_t y;
                /* Parse a line from maps. Each line contains a range that contains many pages. */
                // Example:
                //  00400000-0040b000 r-xp 00000000 08:14 397535                             /usr/bin/cat
                //  0060b000-0060c000 r--p 0000b000 08:14 397535                             /usr/bin/cat
                //  0060c000-0060d000 rw-p 0000c000 08:14 397535                             /usr/bin/cat
                //  02606000-02627000 rw-p 00000000 00:00 0                                  [heap]
                //  7fe7dd935000-7fe7e3e5e000 r--p 00000000 08:14 660050                     /usr/lib/locale/locale-archive
                //  7fe7e3e5e000-7fe7e4016000 r-xp 00000000 08:14 393899                     /usr/lib64/libc-2.17.so

                // TODO: handle a case where huge page spans multiple mappings
                // Normally we would have jumped from 7fffbbe00000 to 7fffbc000000, but because we
                // look at each section, we end up including entries for 7fffbbe02000, 7fffbbe10000
                // etc.
                //
                //
                // 7fffbbe00000-7fffbbe02000 rw-p 00000000 00:00 0
                // 7fffbbe02000-7fffbbe10000 rwxp 00000000 00:00 0
                // 7fffbbe10000-7fffbbe12000 rw-p 00000000 00:00 0
                //
                // clang-format off
                // vaddr=    7fffbbe00000 paddr=      1834400000 present=1 flags=       40040d838: ,COMPOUND_HEAD,,,THP,,,,UPTODATE,DIRTY,LRU,,,,,,MMAP,ANON,,SWAPBACKED,,,,,,,,
                // vaddr=    7fffbbe02000 paddr=      1834402000 present=1 flags=       400411800: ,,COMPOUND_TAIL,,THP,,,,,,,,,,,,MMAP,ANON,,,,,,,,,,
                // vaddr=    7fffbbe10000 paddr=      1834410000 present=1 flags=       400411800: ,,COMPOUND_TAIL,,THP,,,,,,,,,,,,MMAP,ANON,,,,,,,,,,
                // clnag-format on
                {
                    size_t x = i - 1;
                    while (x && buffer[x] != '\n') x--;
                    if (buffer[x] == '\n') x++;
                    while (buffer[x] != '-' && x < sizeof buffer) {
                        char c = buffer[x++];
                        low *= 16;
                        if (c >= '0' && c <= '9') {
                            low += c - '0';
                        } else if (c >= 'a' && c <= 'f') {
                            low += c - 'a' + 10;
                        } else {
                            break;
                        }
                    }
                    while (buffer[x] != '-' && x < sizeof buffer) x++;
                    if (buffer[x] == '-') x++;
                    while (buffer[x] != ' ' && x < sizeof buffer) {
                        char c = buffer[x++];
                        high *= 16;
                        if (c >= '0' && c <= '9') {
                            high += c - '0';
                        } else if (c >= 'a' && c <= 'f') {
                            high += c - 'a' + 10;
                        } else {
                            break;
                        }
                    }
                    lib_name = 0;
                    for (int field = 0; field < 4; field++) {
                        x++;
                        while(buffer[x] != ' ' && x < sizeof buffer) x++;
                    }
                    while (buffer[x] == ' ' && x < sizeof buffer) x++;
                    y = x;
                    while (buffer[y] != '\n' && y < sizeof buffer) y++;
                    buffer[y] = 0;
                    lib_name = buffer + x;
                }
                /* Get info about all pages in this page range with pagemap. */
                {
                    PagemapEntry entry;
                    for (uintptr_t addr = low; addr < high; /* see end of loop */) {

                        uint64_t data;
                        int is_thp = 0;
                        int is_huge = 0;
                        int ret = pagemap_get_entry(&data, pagemap_fd, addr);
                        if (ret == 0) {

                            entry.pfn = data & PM_PFRAME_MASK;
                            entry.soft_dirty = (data >> PM_SOFT_DIRTY) & 1;
                            entry.file_page = (data >> PM_FILE) & 1;
                            entry.swapped = (data >> PM_SWAP) & 1;
                            entry.present = (data >> PM_PRESENT) & 1;

                            if (sizeof(addr) != write(ptdump_fd, &addr, sizeof(addr)))
                            {
                                perror("Error in write addr");
                                return EXIT_FAILURE;
                            }
                            uint64_t paddr = data;
                            uint64_t pflags = 0xffffffffffffffff;

                            int retval = pageflags_get_entry(&pflags, pageflags_fd, entry.pfn);
                            if (pflags & (1<<KPF_THP))
                                is_thp = 1;
                            if (pflags & (1<<KPF_HUGE))
                                is_huge = 1;
                            if (verbose) {
                                printf("%jx,%jx,%u,%u,%u,%u,%s,%lx",
                                        (uintmax_t)addr,
                                        entry.present ? (uintmax_t)entry.pfn: 0,
                                        entry.soft_dirty,
                                        entry.file_page,
                                        entry.swapped,
                                        entry.present,
                                        lib_name,
                                        (retval == 0 ? pflags: 0)
                                      );
                                if (retval == 0) {
                                    printflags(pflags);
                                } else {
                                    printf ("----");
                                }
                                printf ("\n");
                            }
                            if (sizeof(paddr) != write(ptdump_fd, &paddr, sizeof(paddr)))
                            {
                                perror("Error in write paddr");
                                return EXIT_FAILURE;
                            }
                            if (sizeof(pflags) != write(ptdump_fd, &pflags, sizeof(pflags)))
                            {
                                perror("Error in write pflags");
                                return EXIT_FAILURE;
                            }
                        } else {
                            /* TODO always fails for the last page (vsyscall), why? pread returns 0. */
                        }
                        if (is_thp || is_huge) {
                            //printf ("addr = %lx was huge\n", addr);
                            addr += 2*1024*1024; //TODO: need to check what happens with 1 GB pages
                        } else {
                            addr += sysconf(_SC_PAGE_SIZE);
                        }
                    }
                }
                buffer[y] = '\n';
            }
        }
    }
    close(maps_fd);
    close(pagemap_fd);
    close(ptdump_fd);
    return EXIT_SUCCESS;
}
