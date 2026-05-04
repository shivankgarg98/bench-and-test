#include <cstdarg>
#include <string>
#include <cstring>
#include <cstdio>
#include <cstdint>
#include <cassert>
#include <iomanip>
#include <fstream>
#include <iostream>
#include <vector>
#include <unordered_map>
#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <cinttypes>
#ifdef WIN32
#include <io.h>
#else
#include <unistd.h>
#define O_BINARY 0
#endif

#include "kernel-page-flags.h"
#include "parse-page-table.h"
#include "ptdump_to_page_tables.h"

#define CACHELINE_SIZE  (64)

#define HEADER_MAGIC    (0x6c62615465676170) // 'pageTabl'
#define PTDUMP_RECORDS_PER_PROGRESS_UPDATE (0xfffff)

struct cacheline
{
    //uint8_t data[CACHELINE_SIZE];
    std::vector<uint8_t> data;
};

static std::unordered_map <uint64_t, cacheline> memory;
static uint64_t maxPhyAddr = 0;
static uint64_t maxPageTableAddr = 0;
static uint64_t cr3 = 0;
static uint64_t cr3_prev = 0;
static std::unordered_map <long int , uint64_t> pidToCr3;
static uint64_t tableAddr = 0;
uint64_t fourGB = 4*1024*1024*1024ull;

#ifndef WIN32
bool isLinuxMapDump = false;
// https://www.kernel.org/doc/Documentation/x86/x86_64/mm.txt
uint64_t linuxMaxUserspaceVirtAddr = 0x0000800000000000ull;
#endif

typedef uint64_t UINT64;
typedef uint32_t UINT32;
typedef uint8_t UINT8;
typedef uint8_t BYTE;

bool bDebug = false;

#define ALIGNED_2M_BASE(x) ((x)&0xFFFFFFFFFFE00000)
#define ALIGNED_4K_BASE(x) ((x)&0xFFFFFFFFFFFFF000)

static uint64_t debugAddr = 0xffffffffffffffff;
// static uint64_t debugAddr = ALIGNED_2M_BASE(0x200000);

#define ReadPhysicalMemory_2(addr, pBuffer, nElements, pBytesDone)  do { \
    ReadPhysicalMemory(addr, nElements, 8, pBuffer); *pBytesDone = nElements; } while (0)
#define WritePhysicalMemory_2(addr, pBuffer, nElements, pBytesDone)  do { \
    WritePhysicalMemory(addr, nElements, 8, pBuffer); *pBytesDone = nElements; } while (0)

bool is_canonical(uint64_t va) {
    uint64_t allOnes = (0xffff8 >> 3);
    uint64_t allZeroes = 0;

    int vaSize = 48;

    uint64_t vaUpperBits = (va >> (vaSize - 1));

    return (vaUpperBits == allOnes || vaUpperBits == allZeroes);
}

void ReadPhysicalMemory(UINT64 mAddress, uint32_t nElements, uint8_t ElementSizeBits, BYTE *pBuffer)
{
    assert (ElementSizeBits == 8);
    assert (nElements <= CACHELINE_SIZE);

    UINT64 cachelineAddr = mAddress & (~63ull);

    if (memory.find (cachelineAddr) == memory.end())
    {
        memset (pBuffer, 0, nElements);
    }
    else
    {
        int offset = mAddress & 63;
        memcpy (pBuffer, &memory[cachelineAddr].data[offset], nElements);
    }

    if (bDebug ) //&& memory.find(0x40545F8Fc0) != memory.end())
    {
        //mAddress = 0x40545F8Fc0;
        //uint8_t * buffer = &memory[0x40545F8Fc0].data[0x20];
        uint8_t * buffer = pBuffer;
        std::cout << "ReadPhysicalMemory: " << std::setw(16 ) << std::hex << mAddress << std::dec << "\n";
        for (uint32_t i = 0; i < nElements; i++)
        {
            std::cout << std::hex << std::setfill('0') << std::setw (2)<< (uint32_t)buffer[i] << " ";

            if (i % 16 == 15)
                std::cout << "\n";
        }
        std::cout << "\n";
    }
}

void WritePhysicalMemory(UINT64 mAddress, uint32_t nElements, uint8_t ElementSizeBits, const BYTE *pBuffer)
{
    assert (ElementSizeBits == 8);
    assert (nElements <= CACHELINE_SIZE);

    if (mAddress == debugAddr) {
        bDebug = true;
    } else {
        bDebug = false;
    }

    if (bDebug ) //&& ((mAddress & (~63ull)) == 0x40545f8fc0) )
    {
        std::cout << "WritPhysicalMemory: " << std::setw(16 ) << std::hex << mAddress << std::dec << "\n";
        for (uint32_t i = 0; i < nElements; i++)
        {
            std::cout << std::hex << std::setfill('0') << std::setw (2)<< (uint32_t)pBuffer[i] << " ";

            if (i % 16 == 15)
                std::cout << "\n";
        }
        std::cout << "\n";
    }

    UINT64 cachelineAddr = mAddress & (~63ull);
    int offset = mAddress & 63;

    if (memory.find (cachelineAddr) == memory.end())
    {
        cacheline c;
        c.data.resize(CACHELINE_SIZE);
        memset (&c.data[0], 0, CACHELINE_SIZE);
        memcpy (&c.data[offset], pBuffer, nElements);
        //if (cachelineAddr > 0x0003400000000000) {
        //    assert (false);
        //}
        memory.insert (std::make_pair(cachelineAddr, c));
    }
    else
    {
        memcpy (&memory[cachelineAddr].data[offset], pBuffer, nElements);
    }
}

void dumpMemoryToFile (const char * pageTablesFile, uint64_t cr3ForPid)
{
    int fd = open(pageTablesFile, O_CREAT | O_WRONLY | O_TRUNC | O_BINARY
#ifndef WIN32
            , S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH
#endif
            );
    if (fd < 0) {
        perror ("open pageTablesFile");
        return;
    }
    uint64_t header[9] = { 
        HEADER_MAGIC, 
    };
    header[1] = cr3ForPid;
    if (sizeof (header) != write (fd, &header[0], sizeof (header)))
    {
        perror ("error writing header");
        return;
    }

    int record = 0;
    for (auto const& p: memory) {
        //if (p.first > 0x0003400000000000) {
        //    assert (false);
        //}
        if (record > 630000 && false) {
            std::cout << std::hex << p.first << std::dec << "\n";
        }
        record++;
        if (sizeof (uint64_t) != write (fd, &p.first, sizeof (p.first)))
        {
            perror ("error writing address");
            return;
        }
        // write takes size_t on Linux and int on Windows, so ignore warning on windows
        if (CACHELINE_SIZE != write (fd, &p.second.data[0], p.second.data.size()))
        {
            perror ("error writing cacheline data");
            return;
        }
    }
    close (fd);
    std::cout << "Wrote " << record << " records\n";
}

int readMemoryFromFile (const char * pageTablesFile)
{
    int fd = open(pageTablesFile, O_RDONLY | O_BINARY);
    if (fd < 0) {
        perror ("open pageTablesFile");
        return -1;
    }
    uint64_t header[9] = { 
        HEADER_MAGIC, 
    };
    if (sizeof (header) != read (fd, &header[0], sizeof (header)))
    {
        perror ("error reading header");
        close(fd);
        return -1;
    }
    assert (header[0] == HEADER_MAGIC);
    cr3 = header[1];
    cr3_prev = cr3;
    // printf ("read cr3 = 0x%016" PRIx64 "\n", cr3);
    while (1) {
        uint64_t addr;
        cacheline c;

        size_t len = read (fd, &addr, sizeof(addr));
        if (len == 0) {
            close(fd);
            return 0; // EOF
        }

        if (sizeof (addr) != len) {
            std::cerr << "tried reading " << sizeof(addr) << " but read only " << len << " bytes\n";
            perror ("error read addr");
            close(fd);
            return -1;
        }
        c.data.resize(CACHELINE_SIZE);
        len = read (fd, &c.data[0], CACHELINE_SIZE);
        if (CACHELINE_SIZE != len) {
            std::cerr << "tried reading " << CACHELINE_SIZE << " but read only " << len << " bytes\n";
            perror ("error read cacheline data");
            close(fd);
            return -1;
        }
        if(memory.find (addr) == memory.end()){
            memory.insert (std::make_pair(addr, c));
        }else{
           assert(memory[addr].data.size()==c.data.size());
           for(int i=0; i<(int)c.data.size(); i++){
               assert(unsigned((c.data)[i])==unsigned(((memory[addr]).data)[i]));
           }
        }
        if (addr > maxPageTableAddr)
            maxPageTableAddr = addr;
    }
    assert (false);
}

bool pgtableExists() { return cr3 != 0; }

#if !defined(FMT64)
#if defined( WIN32 ) || defined( WIN64 )
#define FMT64 "I64"
#else
#define FMT64 "ll"
#endif
#endif

uint64_t getPML4E(uint64_t cr3, uint64_t addr) {
    UINT32 bytesTransferred = 0;
    uint64_t value = 0;

    uint64_t pml4Base = (cr3 & (BASE_ADDR_MASK));
    uint64_t pml4Index = ((addr >> 39) & 0x1ff) * 8;

    ReadPhysicalMemory_2(pml4Base + pml4Index, (UINT8*)&value, 8, &bytesTransferred);

    return value;
}

uint64_t getPDPE (uint64_t pml4e, uint64_t addr)
{

    UINT32 bytesTransferred = 0;
    uint64_t value = 0;
    uint64_t pdpIndex =  ((addr >> 30) & 0x1ff) * 8;
    uint64_t pdpBase = pml4e;
    pdpBase &= (BASE_ADDR_MASK);
    ReadPhysicalMemory_2(pdpBase + pdpIndex, (UINT8*)&value, 8, &bytesTransferred);
    return value;
}

uint64_t getPDE (uint64_t pdpe, uint64_t addr)
{

    UINT32 bytesTransferred = 0;
    uint64_t value = 0;
    uint64_t pdBase = pdpe;
    uint64_t pdIndex =   ((addr >> 21) & 0x1ff) * 8;
    pdBase &= (BASE_ADDR_MASK);
    ReadPhysicalMemory_2(pdBase + pdIndex, (UINT8*)&value, 8, &bytesTransferred);
    return value;
}

uint64_t getPTE (uint64_t pde, uint64_t addr)
{

    UINT32 bytesTransferred = 0;
    uint64_t value = 0;
    uint64_t ptBase = pde;
    uint64_t ptIndex =   ((addr >> 12) & 0x1ff) * 8;
    ptBase &= (BASE_ADDR_MASK);
    ReadPhysicalMemory_2(ptBase + ptIndex, (UINT8*)&value, 8, &bytesTransferred);
    return value;
}

uint64_t walkPageTable(uint64_t cr3, uint64_t va, uint64_t *x_pml4e,
                       uint64_t *x_pdpe, uint64_t *x_pde,
                       uint64_t *x_pte) {

    if (va == debugAddr) {
        bDebug = true;
    } else {
        bDebug = false;
    }

    if (bDebug)
        printf("cr3 = 0x%016" PRIx64 "\n", cr3);
    uint64_t pml4e = getPML4E(cr3, va);
    if (x_pml4e) *x_pml4e = pml4e;
    if (pml4e == 0)
        return 0;

    if (bDebug)
        printf("pml4e = 0x%016" PRIx64 "\n", pml4e);
    uint64_t pdpe = getPDPE(pml4e, va);
    if (x_pdpe) *x_pdpe = pdpe;
    if (pdpe == 0)
        return 0;

    if (bDebug)
        printf("pdpe = 0x%016" PRIx64 "\n", pdpe);
    uint64_t pde = getPDE(pdpe, va);
    if (x_pde) *x_pde = pde;
    if (pde == 0)
        return 0;

    if (bDebug)
        printf("pde = 0x%016" PRIx64 "\n", pde);
    if (pde & 0x80) {
        if (x_pte) *x_pte = 0;
        uint64_t base = ALIGNED_2M_BASE(pde);
        return base + (va & (0x1fffff));
    } else {
        uint64_t pte = getPTE(pde, va);
        if (x_pte) *x_pte = pte;
        if (pte == 0)
            return 0;

        if (bDebug)
            printf("pte = 0x%016" PRIx64 "\n", pte);
        uint64_t base = ALIGNED_4K_BASE(pte);
        return base + (va & (0xfff));
    }
}

void GeneratePageTableEntry(
    uint64_t cr3,
    uint64_t &tableAddr,
    uint64_t virtAddr,
    uint64_t &phyAddr,
    uint64_t length,
    bool code,
    bool userMode,
    uint64_t offset = 0
)
{
    UINT32 bytesTransferred = 0;

    int globalBit;
    int userSuperBit;
	int rwBit = 2;
	uint64_t nxBit = 0;

    if (userMode) {
        globalBit = 0;
        userSuperBit = 0x4;
    } else {
		globalBit = 0x100;
		userSuperBit = 0;
	}
#if 0
	if (code) {
		rwBit = 0;
		nxBit = 0;
	} else {
		rwBit = 2;
		nxBit = (1ull << 63);
	}
#endif
    uint64_t pml4Base = (cr3 & (BASE_ADDR_MASK));
    uint64_t value = 0;

    uint64_t pageSize = -1;
    if (length == 0x1000) {
        pageSize = 0x1000;
    }
    else if (length > 0x1000) {
        pageSize = 2 * 1024 * 1024;
        // virt address is allocated down to cover the "head"
        //virtAddr = virtAddr & (pageSize - 1);
        // phyAddr should jump to the next 2MB aligned address
        //assert (phyAddr == ((phyAddr + pageSize - 1) & (~0x1FFFFFull)) );
    }
    else {
        assert(false && "Invalid length");
    }
    //assert(virtAddr & (pageSize - 1) == 0);
    //assert( (phyAddr & (pageSize - 1)) == 0);

    uint64_t uninitialized = 0; //0xfffffffffffff000

    uint64_t paddr = phyAddr;
    //for (uint64_t addr = virtAddr; addr <= (virtAddr + length - 1); /* addr += pageSize */)
    uint64_t addr = virtAddr; 
    {
        uint64_t pml4Index = ((addr >> 39) & 0x1ff) * 8;
        uint64_t pdpIndex =  ((addr >> 30) & 0x1ff) * 8;
        uint64_t pdIndex =   ((addr >> 21) & 0x1ff) * 8;
        uint64_t ptIndex =   ((addr >> 12) & 0x1ff) * 8;

        uint64_t pdpBase = 0;
        uint64_t pdBase = 0;
        uint64_t ptBase = 0;

        ReadPhysicalMemory_2(pml4Base + pml4Index, (UINT8*)&value, 8, &bytesTransferred);
        value &= (BASE_ADDR_MASK);
        assert(bytesTransferred == 8);
        if (value == uninitialized)
        {
            value = tableAddr | 0x67;
            WritePhysicalMemory_2(pml4Base + pml4Index, (UINT8*)&value, 8, &bytesTransferred);
            tableAddr += 4096;
        }

        ReadPhysicalMemory_2(pml4Base + pml4Index, (UINT8*)&pdpBase, 8, &bytesTransferred);
        pdpBase &= (BASE_ADDR_MASK);
        ReadPhysicalMemory_2(pdpBase + pdpIndex, (UINT8*)&value, 8, &bytesTransferred);
        value &= (BASE_ADDR_MASK);
        if (value == 0)
        {
            value = tableAddr | 0x67;
            WritePhysicalMemory_2(pdpBase + pdpIndex, (UINT8*)&value, 8, &bytesTransferred);
            tableAddr += 4096;
        }

        ReadPhysicalMemory_2(pdpBase + pdpIndex, (UINT8*)&pdBase, 8, &bytesTransferred);
        pdBase &= (BASE_ADDR_MASK);
        ReadPhysicalMemory_2(pdBase + pdIndex, (UINT8*)&value, 8, &bytesTransferred);
        value &= (BASE_ADDR_MASK);
        if (value == 0)
        {
            if (pageSize == 2 * 1024 * 1024) {
				uint64_t flags = (0x61 | 0x80 | globalBit | userSuperBit | rwBit | nxBit);
                value = paddr | flags;
                WritePhysicalMemory_2(pdBase + pdIndex, (UINT8*)&value, 8, &bytesTransferred);
            }
            else {
                value = tableAddr | 0x67;
                WritePhysicalMemory_2(pdBase + pdIndex, (UINT8*)&value, 8, &bytesTransferred);
                tableAddr += 4096;
            }
        }
        else if (value & (1 << 7)) // present bit is est
        {
            phyAddr = value & (~0x1FFFFFull);
            //goto loop_continue;
        }

        if (pageSize == 0x1000)
        {
            ReadPhysicalMemory_2(pdBase + pdIndex, (UINT8*)&ptBase, 8, &bytesTransferred);
            ptBase &= (BASE_ADDR_MASK);
            ReadPhysicalMemory_2(ptBase + ptIndex, (UINT8*)&value, 8, &bytesTransferred);
            value &= (BASE_ADDR_MASK);
            if (value == 0)
            {
				uint64_t flags = (0x61 | globalBit | userSuperBit | rwBit | nxBit);
                value = paddr | flags;
                WritePhysicalMemory_2(ptBase + ptIndex, (UINT8*)&value, 8, &bytesTransferred);
            }

        }

        //UINT8 buffer[] = { 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90 };
        //for (int offset = 0; offset < 2 * 1024 * 1024; offset += 8) {
        //    WritePhysicalMemory_2(paddr + offset, (UINT8*)&buffer, 8, &bytesTransferred);
        //}
        if (bDebug)
            printf("vaddr=%16" PRIx64 " paddr=%16" PRIx64 " %16" PRIx64 " %16" PRIx64 " %16" PRIx64 " %16" PRIx64 "\n", addr, paddr, pml4Base + pml4Index, pdpBase + pdpIndex, pdBase + pdIndex, ptBase + ptIndex);

        /*
        paddr += pageSize;
        loop_continue:
        if (addr + pageSize < addr)
            break;
        else
            addr = (addr + pageSize) & (~(pageSize - 1)); // align to next page boundary
        */
    }
    //phyAddr += length;
    //phyAddr = (phyAddr + pageSize) & (~(pageSize - 1)); // align to next page boundary

}

void calculateMaxPhyAddr (uint64_t virtAddr, uint64_t phyAddr, uint64_t pflags, bool present)
{
    bool huge = IS_HUGE(pflags);
    uint64_t pageSize = huge ? 2*1024*1024 : 4096;
    
    phyAddr += pageSize;
    if (phyAddr > maxPhyAddr)
        maxPhyAddr = phyAddr;
}

void GeneratePageTableEntryWrapper (uint64_t virtAddr, uint64_t phyAddr, uint64_t pflags, bool present)
{
    bool huge = IS_HUGE(pflags);
    //bool pgtable = paddr.pflags & (1<<KPF_P // TODO: newer kernels have KPF_PGTABLE
    if (ALIGNED_2M_BASE(virtAddr) == debugAddr) {
        printf ("%016" PRIx64 " %016" PRIx64 " huge=%d\n", virtAddr, phyAddr, huge);
        bDebug = true;
    } else {
        bDebug = false;
    }

    assert(virtAddr);
    // there might be pages not mapped but not used in the traces
    if (!phyAddr || !present || ( pflags & (1<<KPF_NOPAGE) )) {
        return;
    }

    bool userMode = true;
#ifndef WIN32
    if (isLinuxMapDump) {
        if (virtAddr >= linuxMaxUserspaceVirtAddr) {
            userMode = false;
            std::cout << "kernel address (" << std::hex << virtAddr << std::dec << ") unexpected\n";
        }
    }
#endif
    bool code = false;
    uint64_t pa = walkPageTable(cr3, virtAddr);
    if (virtAddr == debugAddr) {
        printf("VA=%" PRIx64 ", phyAddr=%" PRIx64 " page walk result=%" PRIx64 "\n", virtAddr,
               phyAddr, pa);
    }
    if (IS_COMPOUND_TAIL(pflags)) {
        printf("Unexpected COMPOUND_TAIL: ");
        printf("VA=%" PRIx64 ", phyAddr=%" PRIx64 " page walk result=%" PRIx64 "\n", virtAddr,
               phyAddr, pa);
    }
    if (pa != 0 && pa != phyAddr) {
        printf("VA=%" PRIx64 ", should map to pa=%" PRIx64 " but already mapped to pa=%" PRIx64 "\n", virtAddr, phyAddr,
               pa);
        assert(false);
    }

    GeneratePageTableEntry(cr3, tableAddr, virtAddr, phyAddr, huge ? 2*1024*1024 : 4096, code, userMode);
    pa = walkPageTable(cr3, virtAddr);
    if (pa != phyAddr) {
        printf("VA=%" PRIx64 ", expected pa=%" PRIx64 " got pa=%" PRIx64 "\n", virtAddr, phyAddr, pa);
        assert(false);
    }
}

// CPU id is read using rdtscp which returns the value of msr_tsc_aux
// Linux encodes NUMA node and CPU information in this MSR
int rdtscp_to_core(int msr_tsc_aux) { return (msr_tsc_aux & 0xfff); }

off_t getFileSize (const char * filename)
{
    struct stat buf;
    if (stat(filename, &buf) == -1) {
        perror((std::string("stat: ") + filename).c_str());
        return -1;
    }
    return buf.st_size;
}

bool allEntriesHuge(ptdumpEntry *entries) {
    for (int i = 0; i < 512; i++) {
        if (!IS_HUGE(entries[i].pa.pflags))
            return false;
    }
    return true;
}

void clearHugeBit(ptdumpEntry *entries) {
    for (int i = 0; i < 512; i++) {
        entries[i].pa.pflags &= ~((1ull << KPF_THP) | (1ull << KPF_HUGE));
    }
}

void readPtDumpifstream(const char *filename, ptdumpEntryProc func, bool progressUpdate, ptdumpEntryProc2 func2) {
    off_t filesize = getFileSize(filename);
    std::ifstream src(filename, std::ios::binary);

    uint64_t prev2Mpage = 0;
    bool prev2MpageHuge = false, sawNew2Mpage = false;

    int numEntriesNotPresent = 0;

    off_t numEntries = filesize / sizeof(ptdumpEntry);
    ptdumpEntry *entries = new ptdumpEntry[numEntries];

    if (progressUpdate)
        printf("filesize = %ld, sizeof(ptdumpEntry) = %zd, numEntries = %ld\n", filesize,
               sizeof(ptdumpEntry), numEntries);

    src.read((char *)entries, filesize);

    for (int i = 0; i < numEntries; i++) {
        uint64_t addr = entries[i].va;
        phyAddr paddr = entries[i].pa;

        // printf("Entry %d: addr= %" PRIx64 " and curAddr= %" PRIx64 "\n", i, addr, paddr.paddr);

        if (!is_canonical(addr)) {
            std::cout << "non-canonical address (" << std::hex << addr << std::dec << ") ignored\n";
            continue;
        }

        bool present = IS_PRESENT(paddr);
        uint64_t curAddr = GET_PFN(paddr) << 12;

        // If this is a huge page then all entries must be huge
        //    If that is not true then mark everything as not-huge
        //
        // remember the last 2M page seen
        //    If we see later entries marked as huge we need to clear them
        if (present) {
            bool have4kEntriesForHugePages = false;
            if (have4kEntriesForHugePages) {
                if (addr == ALIGNED_2M_BASE(addr)) {
                    bool huge = IS_HUGE(paddr.pflags);
                    if (huge) {
                        assert(i + 512 <= numEntries);
                        if (!allEntriesHuge(&entries[i])) {
                            printf("Huge page %" PRIx64 " has non-huge entries. Marking all as non-huge\n", addr);
                            clearHugeBit(&entries[i]);
                            huge = false;
                        }
                    }
                    // Save the last seen 2M huge page
                    prev2Mpage = addr;
                    prev2MpageHuge = huge;
                    sawNew2Mpage = true;
                } else {
                    if (prev2Mpage == ALIGNED_2M_BASE(addr)) {
                        bool huge = IS_HUGE(paddr.pflags);
                        if (huge != prev2MpageHuge) {
                            // we already handled the case where prev2MpageHuge && !huge above
                            // by clearing huge bit
                            assert(!prev2MpageHuge && huge);
                            if (sawNew2Mpage) {
                                printf("     Page %" PRIx64 " is not huge but has hugepage entries (e.g. %" PRIx64
                                       "). Marking all such "
                                       "pages as non-huge\n",
                                       prev2Mpage, addr);
                                sawNew2Mpage = false;
                            }
                            paddr.pflags &= ~((1ull << KPF_THP) | (1ull << KPF_HUGE));
                        }
                    } else {
                        if (IS_HUGE(paddr.pflags)) {
                            printf("Saw huge page address %" PRIx64 " but did not see base address %" PRIx64
                                   " earlier\n",
                                   addr, ALIGNED_2M_BASE(addr));
                        }
                    }
                }
            }
        } else {
            paddr.pflags = 0;
            curAddr = 0;
            numEntriesNotPresent++;
        }

        if (IS_COMPOUND_HEAD(paddr.pflags)) {
            if (addr != ALIGNED_2M_BASE(addr)) {
                printf("WARNING: Addr %" PRIx64
                       " is not a 2M base address but COMPOUND_HEAD flag is set! Turning it off\n",
                       addr);
                paddr.pflags &= ~((1ull << KPF_COMPOUND_HEAD));
            }
        }

        if (func)
            func(addr, curAddr, paddr.pflags, present);
        else if (func2)
            func2(addr, paddr);

        if (progressUpdate) {
            if ((i & PTDUMP_RECORDS_PER_PROGRESS_UPDATE) == 0) {
                printf("%d records read (%.1f%%)\n", i, (i * 24.0 * 100 / filesize));
            }
        }
    }

    if (numEntriesNotPresent > 0)
        printf("\n    *** %d entries out of %ld not present ***\n", numEntriesNotPresent, numEntries);
    delete[] entries;
}

uint64_t createZeroFilledPtdump (const char * filename, const char * outfile, uint64_t startAddr)
{
#if 0
    printf ("pass 1: reading ptdump.bin to get max phy addr\n");
    assert (maxPhyAddr == 0);
    readPtDumpifstream(filename, calculateMaxPhyAddr);
    assert (maxPhyAddr > 0);

    std::string outfile (filename);
    outfile.replace (outfile.length() - 4, 4, ".zero-filled.bin");
    std::cout << "Writing to " << outfile << "\n";
#endif

    off_t filesize = getFileSize(filename);
    std::ifstream src(filename, std::ios::binary);
    std::ofstream dst(outfile, std::ios::binary);

    uint64_t nextAddr = startAddr;

    for (int i = 0; i < filesize/24; i++) {
        uint64_t addr;
        phyAddr paddr;

        src.read((char*)&addr, sizeof (addr));
        src.read((char*)&paddr, sizeof (paddr));
        //src.read((char*)&paddr.paddr, sizeof (paddr.paddr));
        //src.read((char*)&paddr.pflags, sizeof (paddr.pflags));

        //std::cout << std::hex << "addr: " << addr << std::dec << "\n";

        bool present = IS_PRESENT(paddr);
        uint64_t curAddr = GET_PFN(paddr) << 12;
        if (!present || !curAddr || (paddr.pflags & (1 << KPF_NOPAGE))) {
            assert(!present);
            // bool huge = IS_HUGE(paddr.pflags);

            // uint64_t pageSize = huge ? 2*1024*1024 : 4096;
            uint64_t pageSize = 4096;

            nextAddr = (nextAddr + pageSize - 1) & (~(pageSize - 1)); // align to next page boundary
            paddr.pflags = 0;
            paddr.paddr = (nextAddr >> 12) | (1ull << PM_PRESENT);
            nextAddr += pageSize;
        }
        dst.write ((char*)&addr, sizeof (addr));
        dst.write ((char*)&paddr.paddr, sizeof (paddr.paddr));
        dst.write ((char*)&paddr.pflags, sizeof (paddr.pflags));

        if ((i & PTDUMP_RECORDS_PER_PROGRESS_UPDATE) == 0) {
            printf ("%d records read (%.1f%%)\n", i, (i*24.0*100/filesize));
        }
    }
    return nextAddr;
}

#if 0
void processPtdump (const char * filename, ptdumpEntryProc func)
{
    off_t filesize = getFileSize(filename);

    int fd = open (filename, O_RDONLY);
    if (fd < 0) {
        perror ("open");
        return;
    }
    int totalRecordsRead = 0;
    while (1) {
        uint64_t addr;
        phyAddr paddr;

        ssize_t len = read (fd, &addr, sizeof(addr));
        if (len == 0) {
            printf ("%d records read (%.1f%%)\n", totalRecordsRead, (totalRecordsRead*24.0*100/filesize));
            return; // EOF
        }

        if (sizeof (addr) != len) {
            perror ("error read addr");
            return;
        }
        if (sizeof (paddr.paddr) != read (fd, &paddr.paddr, sizeof(paddr.paddr))) {
            perror ("error read paddr.paddr");
            return;
        }
        if (sizeof (paddr.pflags) != read (fd, &paddr.pflags, sizeof(paddr.pflags))) {
            perror ("error read paddr.pflags");
            return;
        }
        bool present = IS_PRESENT(paddr);
        uint64_t curAddr = GET_PFN(paddr) << 12;
        func (addr, curAddr, paddr.pflags, present);
        totalRecordsRead ++;

        if ((totalRecordsRead & PTDUMP_RECORDS_PER_PROGRESS_UPDATE) == 0) {
            printf ("%d records read (%.1f%%)\n", totalRecordsRead, (totalRecordsRead*24.0*100/filesize));
        }
    }
}
#endif

uint64_t getCr3Val ()
{
    return cr3;
}

uint64_t getCr3ValPrev ()
{
    return cr3_prev;
}

void setCr3Val (uint64_t newcr3)
{
    cr3 = newcr3;
}

void setCr3ValPrev (uint64_t newcr3)
{
    cr3_prev = newcr3;
}

uint64_t getMaxPageTableAddr ()
{
    //uint64_t oneGB = 1024*1024*1024ull;
    //return (maxPageTableAddr + oneGB - 1) & (~(oneGB - 1));
    return (maxPageTableAddr / 4096) * 4096 + 4096;
}
    
uint64_t appendAddrsToPtdump(const char * modified_ptdump_bin, const char * addr_bin, uint64_t startAddr)
{
    off_t addr_bin_size = getFileSize(addr_bin);
    uint64_t addr_bin_entries = addr_bin_size / 8; // each address is a qword

    uint64_t phyAddr = startAddr;

    int fd = open (addr_bin, O_RDONLY);
    if (fd < 0) {
        perror ("open addr_bin");
        return -1;
    }

    uint64_t * addr_list = new uint64_t[addr_bin_entries];
    //assert (addr_bin_size <= sizeof (addr_list));

    if (addr_bin_size != read(fd, addr_list, addr_bin_size)) {
        perror ("read addr_bin");
    }
    close (fd);

    int out_fd = open (modified_ptdump_bin, O_APPEND | O_WRONLY | O_BINARY); 

    for (int i = 0; i < (addr_bin_size / 8); i++) {
        bool userMode = true;
        //std::cout << std::hex << "Addr: " << addr_list[i] << std::dec << "\n";
#ifndef WIN32
        if (isLinuxMapDump) {
            if (addr_list[i] >= linuxMaxUserspaceVirtAddr) {
                userMode = false;
                std::cout << "kernel address (" << std::hex << addr_list[i] << std::dec << ") unexpected\n";
            }
        }
#endif
        uint64_t buf[3] = { addr_list[i], (phyAddr >> 12) | (1ull<<PM_PRESENT), 0 };
        phyAddr += 4096;
        if (24 != write (out_fd, buf, sizeof (buf))) {
            perror("write to modified ptdump");
	    assert (false);
        } 
    }
    delete [] addr_list;
    close (out_fd);
    return phyAddr;
}

long int getPidFromPtdump (const char * filename)
{
    const char * last_slash = strrchr (filename, '/');
    const char * start;
    if (last_slash) {
        start = last_slash + 1;
    } else {
        start = filename;
    }
    assert (strncmp (start, "ptdump-", strlen ("ptdump-")) == 0);
    start = start + strlen ("ptdump-");

    char * end;
    long int pid = strtol (start, &end, 10);

    //assert (pid > 0 && pid <= (2*1024*1024));

    if (true) {
        const char * stop = strchr (start, '.');
        if (stop != end) {
            printf("error occurred while getting PID from ptdump filename\n");
        }
    }
    return pid;
}

void createModifiedPtdump (char * filenames[], int count)
{
    assert (count % 2 == 0);
    // Go through all the ptdumps and find highest physical address
    printf ("pass 1: reading ptdump.bin to get max phy addr\n");
    for (int i = 0; i < count; i += 2) {
        const char * filename = filenames [i];
        long int pid = getPidFromPtdump(filename);

        assert (maxPhyAddr == 0 || i > 0);
        //processPtdump(filename, calculateMaxPhyAddr);
        readPtDumpifstream(filename, calculateMaxPhyAddr);

        printf ("filename = %s, pid = %ld, maxPhyAddr is %" PRIx64 "\n", filename, pid, maxPhyAddr);
    }
    // assert (maxPhyAddr > 0);
    uint64_t startAddr = maxPhyAddr;
    if (startAddr < fourGB)
        startAddr = fourGB;


    for (int i = 0; i < count; i += 2) {
        const char * filename = filenames [i];
        std::string outfile (filename);
        outfile.replace (outfile.length() - 4, 4, ".modified.bin");
        std::cout << "Writing to " << outfile << "\n";

#if 0
        std::ifstream src(filename, std::ios::binary);
        std::ofstream dst(outfile, std::ios::binary);

        dst << src.rdbuf();
        src.close();
        dst.close();
#endif
        //readPtDumpifstream(filename, fillHolesAndWrite);
        startAddr = createZeroFilledPtdump(filename, outfile.c_str(), startAddr);
        startAddr = appendAddrsToPtdump (outfile.c_str(), filenames[i+1], startAddr);
    }
}

void createPageTables (char * filenames[], int count, bool cr3equalpid)
{
    // Go through all the ptdumps and find highest physical address
    printf ("pass 1: reading ptdump.bin to get max phy addr\n");
    for (int i = 0; i < count; i++) {
        const char * filename = filenames [i];
        long int pid = getPidFromPtdump(filename);

        assert (maxPhyAddr == 0 || i > 0);
        //processPtdump(filename, calculateMaxPhyAddr);
        readPtDumpifstream(filename, calculateMaxPhyAddr);

        printf ("filename = %s, pid = %ld, maxPhyAddr is %" PRIx64 "\n", filename, pid, maxPhyAddr);
    }
    assert (maxPhyAddr > 0);
    tableAddr = maxPhyAddr + 4096;

    // Allocate all CR3 pages
    for (int i = 0; i < count; i++) {
        const char * filename = filenames [i];
        long int pid = getPidFromPtdump(filename);
        pidToCr3 [pid] = cr3equalpid ? pid : tableAddr;
        printf ("filename = %s, pid = %ld, cr3=%" PRIx64 "\n", filename, pid, pidToCr3[pid]);
        tableAddr += cr3equalpid ? 0 : 4096;
    }

    printf ("pass 2: creating page tables\n");

    for (int i = 0; i < count; i++) {
        const char * filename = filenames [i];
        long int pid = getPidFromPtdump(filename);
        printf ("Processing %s ...\n", filename);
        //processPtdump(filename, GeneratePageTableEntryWrapper);
        cr3 = pidToCr3[pid];
        readPtDumpifstream(filename, GeneratePageTableEntryWrapper);
    }

    printf ("writing page tables\n");
    for (int i = 0; i < count; i++) {
        const char * filename = filenames [i];
        long int pid = getPidFromPtdump(filename);
        uint64_t cr3ForPid = pidToCr3[pid];

        std::string pgtbl (filename);
        pgtbl.replace(pgtbl.rfind("ptdump-"), strlen("ptdump-"), "pageTablesFile-");
        printf ("Generating %s ...\n", pgtbl.c_str());
        dumpMemoryToFile(pgtbl.c_str(), cr3ForPid);
    }
}

void printflags (uint64_t pflags)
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

void findPtdumpEntry (const char * filename, uint64_t vaToLookup)
{
    off_t filesize = getFileSize(filename);
    std::ifstream src(filename, std::ios::binary);

    //printf("findPtdumpEntry: file: %s, size: %ld\n", filename, filesize);

    for (int i = 0; i < filesize/24; i++) {
        uint64_t addr;
        phyAddr paddr;

        src.read((char*)&addr, sizeof (addr));
        src.read((char*)&paddr, sizeof (paddr));
        //src.read((char*)&paddr.paddr, sizeof (paddr.paddr));
        //src.read((char*)&paddr.pflags, sizeof (paddr.pflags));

        //std::cout << std::hex << "addr: " << addr << std::dec << "\n";

        bool present = IS_PRESENT(paddr);
        uint64_t curAddr = GET_PFN(paddr) << 12;
        //func (addr, curAddr, paddr.pflags, present);
        if (addr == vaToLookup || vaToLookup == 0) {
            printf("vaddr=%16" PRIx64 " paddr=%16" PRIx64 " present=%d flags=%16" PRIx64 ": ", addr, curAddr, present, paddr.pflags);
            printflags(paddr.pflags);
            printf ("\n");
        }
    }
}

void test (char *argv[], int start, int end)
{
    readMemoryFromFile(argv[start]);
    //for (uint64_t addr : { 0xb31248ull, 0x2449f986ull, 0x59310fcdbc0ull }) {

    bDebug = true;
    for (int i = start + 1; i < end; i++) {

        uint64_t addr = strtoull (argv[i], NULL, 16);

	printf ("addr = 0x%016" PRIx64 "\n", addr); 
        uint64_t pml4e = getPML4E(cr3, addr);
        printf ("cr3 = 0x%016" PRIx64 "\n", cr3);
        printf ("pml4e = 0x%016" PRIx64 "\n", pml4e);
        uint64_t pdpe = getPDPE(pml4e, addr);
        printf ("pdpe = 0x%016" PRIx64 "\n", pdpe);
        uint64_t pde = getPDE(pdpe, addr);
        printf ("pde = 0x%016" PRIx64 "\n", pde);
        if (pde & 0x80) {
        } else {
            uint64_t pte = getPTE(pde, addr);
            printf ("pte = 0x%016" PRIx64 "\n", pte);
	    uint64_t base = ALIGNED_4K_BASE(pte);
            printf ("pa = 0x%016" PRIx64 "\n", base+ (addr & (0xfff)));
        }
    }
}

#ifdef STANDALONE
#if 0
uint64_t getMaxPhyAddr ()
{
    uint64_t oneGB = 1024*1024*1024ull;
    return (maxPhyAddr + oneGB - 1) & (~(oneGB - 1));
}
#endif

#ifndef WIN32
int main (int argc, char *argv[]) __attribute__((weak));
#endif

int main (int argc, char *argv[])
{
    if (argc < 3)
    {
        printf("Usage: %s create-page-tables   ptdump-binary-file (can also specify space seperated multiple files)\n", argv[0]);
        printf("    or %s append-addrs         ptdump-binary-file addr.bin\n", argv[0]);
        printf("    or %s find                 ptdump-binary-file address (specifying 0 prints all entries)\n",
               argv[0]);
        printf("    or %s walk                 page-table-file address\n", argv[0]);
        printf("    or %s max [-q]             ptdump-binary-file\n", argv[0]);
        printf("    or %s test\n", argv[0]);
        printf("    or %s create-page-tables   cr3-equal-pid  ptdump-binary-file (sets cr3 equal to pid value in ptdump-pid.bin)\n", argv[0]);
        return 0;
    }
    if (strcmp (argv[1], "create-page-tables") == 0) {
	if(strcmp (argv[2], "cr3-equal-pid") ==0){
	        createPageTables(argv + 3, argc - 3, true);
	}else{ 
	        createPageTables(argv + 2, argc - 2, false);
	}
    } else if (strcmp (argv[1], "append-addrs") == 0) {
        createModifiedPtdump (argv + 2, argc -2);
    //} else if (strcmp (argv[1], "fill") == 0) {
        //assert (false);
        // createZeroFilledPtdump(argv[2]);
    } else if (strcmp (argv[1], "find") == 0) {
        findPtdumpEntry(argv[2], strtoull(argv[3], NULL, 16));
    } else if (strcmp (argv[1], "walk") == 0) {
        test(argv, 2, argc);
    } else if (strcmp (argv[1], "max") == 0) {
        bool verbose = true;

        int firstFileIndex = 2;
        if (strcmp (argv[2], "-q") == 0) {
            verbose = false;
            firstFileIndex = 3;
        }

        for (int i = firstFileIndex; i < argc; i++) {
            readPtDumpifstream(argv[i], calculateMaxPhyAddr, verbose);
            if (verbose) {
                std::cout << argv[i] << ": max phy addr: " << std::hex << maxPhyAddr << std::dec << "\n";
            } else {
                std::cout << std::hex << maxPhyAddr << std::dec << "\n";
            }
        }
    } else {
        std::cout << "Unknown option: '" << argv[1] << "'\n";
    }
    return 0;
}
#endif

#if 0
struct smaps_entry {
    uint64_t start;
    uint64_t end;
    uint64_t huge;
};

int main (int argc, char *argv[])
{
    if (argc != 2)
    {
        printf ("Usage: %s smaps-binary-file\n", argv[0]);
        return 0;
    }
    uint64_t cr3 = 0xe2000;
    uint64_t tableAddr = 1024*1024ull;
    uint64_t phyAddr = 4*1024*1024*1024ull;
    //GeneratePageTableEntry(cr3, tableAddr, 0xFFFFFE0000000000, cpu_entry_area_paddr, 0x1000, "");
    //GeneratePageTableEntry(cr3, tableAddr, 0xFFFFFE0000001000, cpu_entry_area_paddr, 0x1000, "");

    int fd = open (argv[1], O_RDONLY);
    if (fd < 0) {
        perror ("open");
        return 0;
    }
    while (1) {
        smaps_entry entry;

        ssize_t len = read (fd, &entry, sizeof(entry));
        if (len == 0) break; // EOF

        if (sizeof (entry) != len) {
            perror ("error read entry");
            break;
        }
        printf ("%16lx, %16lx, %16lx\n", entry.start, entry.end, entry.huge);
        GeneratePageTableEntry(cr3, tableAddr, entry.start, phyAddr, entry.end - entry.start, "");
    }
    return 0;
}
#endif
