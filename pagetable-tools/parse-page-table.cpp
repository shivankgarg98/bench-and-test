#undef NDEBUG
#include <cassert>
#include <unordered_map>
#include <iostream>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>
#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#ifdef WIN32
#include <io.h>
#else
#include <unistd.h>
#endif
#include "kernel-page-flags.h"

#include "parse-page-table.h"
#include "ptdump_to_page_tables.h"

std::unordered_map<uint64_t, phyAddr > virt2phy;
static uint64_t maxPhyAddr = 0;
static uint64_t debugAddr = 0;
static bool parsePTbindumpCalled = false;

void updateMap(uint64_t addr, phyAddr &paddr) {
    if (addr == debugAddr)
        std::cout << "Adding virt addr: " << std::hex << addr << ", phy: " << paddr.paddr << ", flags: " << paddr.pflags
                  << std::dec << "\n";
    //virt2phy.insert(std::make_pair<uint64_t, phyAddr>((uint64_t)addr, (phyAddr)paddr));
    virt2phy.insert({addr, paddr});

    uint64_t curAddr = GET_PFN(paddr) << 12;
    if (curAddr > maxPhyAddr)
        maxPhyAddr = curAddr;
}

void addPhyaddrForVirtaddr(uint64_t va, uint64_t pa) {
    phyAddr paddr;

    paddr.pflags = 0;
    paddr.paddr = (pa >> 12) | (1ull << PM_PRESENT);

    updateMap(va & BASE_ADDR_MASK, paddr);
    parsePTbindumpCalled = true;
}

#if 1
void parsePTbindumpOld(const std::string &filename) {
    int fd = open (filename.c_str(), O_RDONLY);
    if (fd < 0) {
        perror (("Failed to open: " + filename).c_str());
        assert (false && "failed to open ptdump");
        return;
    }
    while (1) {
        uint64_t addr;
        phyAddr paddr;

        size_t len = read (fd, &addr, sizeof(addr));
        if (len == 0) return; // EOF

        if (sizeof (addr) != len) {
            perror ("error read addr");
            assert (false && "error reading addr in parsePTbindump");
            return;
        }
        if (sizeof (paddr.paddr) != read (fd, &paddr.paddr, sizeof(paddr.paddr))) {
            perror ("error read paddr.paddr");
            assert (false && "error reading paddr in parsePTbindump");
            return;
        }
        if (sizeof (paddr.pflags) != read (fd, &paddr.pflags, sizeof(paddr.pflags))) {
            perror ("error read paddr.pflags");
            assert (false && "error reading pflags in parsePTbindump");
            return;
        }
        updateMap(addr, paddr);
    }
}
void parsePTbindump(const std::string &filename) {
    parsePTbindumpCalled = true;
    readPtDumpifstream(filename.c_str(), nullptr, false, updateMap);
}
#else

void populateVirtPhyMap (uint64_t virtAddr, uint64_t phyAddr, uint64_t pflags)
{
}

void parsePTbindump (const std::string &filename)
{
    processPtdump(filename, populateVirtPhyMap);
}
#endif

bool getPhyaddrForVirtaddr (uint64_t vaddr, phyAddr * paddr)
{
    auto val = virt2phy.find(vaddr & 0xfffffffffffff000ull);
    if (val != virt2phy.end()) {
        *paddr = val->second;
        return true;
    }
    if (vaddr == debugAddr)
        std::cout << "getPhyaddrForVirtaddr: did not find " << std::hex << vaddr << std::dec << "\n";
    // drop-maps (dump-page-table) lists every 4k address for huge pages also
    // parse-smaps.py lists only one entry for 2 MB pages to save space
    // 2MB pages may be THP or HUGE
    val = virt2phy.find(vaddr & 0xFFFFFFFFFFE00000ull);
    if (val != virt2phy.end()) {
        phyAddr localAddr = val->second;
        uint64_t pfn = GET_PFN(localAddr);
        bool present = IS_PRESENT(localAddr);
        bool nopage = (localAddr.pflags & (1 << KPF_NOPAGE));
        bool huge = (IS_HUGE(localAddr.pflags));
        if (pfn && present && !nopage && huge) {
            *paddr = localAddr;
            paddr->paddr += ((vaddr & 0x1fffff) >> 12);
            return true;
        } else {
            std::ostringstream msg;
            msg << "2M address found but problems with phy addr or flags\n"
                << "virt addr: " << std::hex << vaddr << ", phy: " << localAddr.paddr
                << ", flags: " << localAddr.pflags << std::dec << " present: " << present
                << " nopage: " << nopage << " huge: " << huge << "\n";
            std::cerr << msg.str();
        }
    }
    if (vaddr == debugAddr)
        std::cout << "getPhyaddrForVirtaddr: did not find " << std::hex << vaddr << std::dec << "\n";
    return false;
}

#if 0
uint64_t getMaxPhyAddr ()
{
    uint64_t oneGB = 1024*1024*1024ull;
    return (maxPhyAddr + oneGB - 1) & (~(oneGB - 1));
}
#endif

bool ptdumpExists ()
{
    //return ! virt2phy.empty();
    return parsePTbindumpCalled;
}

#ifdef TEST_STANDALONE
int main(int argc, char *argv[])
{
    if (argc > 1) {
        parsePTbindump(argv[1]);

        phyAddr paddr;
        std::cout << std::boolalpha << getPhyaddrForVirtaddr (0x00007f3fe10ad720, &paddr) << "\n";

        for ( auto it = virt2phy.begin(); it != virt2phy.end(); ++it ) {
            paddr = it->second;
            if ((it->second.pflags & (1<<KPF_THP)) || (it->second.pflags & (1<<KPF_HUGE)))
                std::cout << std::hex << it->first << ", " << it->second.paddr
                    << " " << it->second.pflags 
                    << " " << GET_PFN(paddr)
                    << std::dec << "\n";
        }
    }
    return 0;
}
#endif
