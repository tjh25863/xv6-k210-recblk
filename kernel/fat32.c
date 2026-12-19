#include "include/param.h"
#include "include/types.h"
#include "include/riscv.h"
#include "include/spinlock.h"
#include "include/sleeplock.h"
#include "include/buf.h"
#include "include/proc.h"
#include "include/stat.h"
#include "include/fat32.h"
#include "include/string.h"
#include "include/printf.h"
#include "include/disk.h"
#include "include/blockipc.h"

static int
name_is_equal(const char *a, const char *b)
{
    while (*a && *b) {
        char left = *a++;
        char right = *b++;
        if (left >= 'A' && left <= 'Z')
            left += 'a' - 'A';
        if (right >= 'A' && right <= 'Z')
            right += 'a' - 'A';
        if (left != right)
            return 0;
    }
    return *a == *b;
}

/* fields that start with "_" are something we don't use */

typedef struct short_name_entry {
    char        name[CHAR_SHORT_NAME];
    uint8       attr;
    uint8       _nt_res;
    uint8       _crt_time_tenth;
    uint16      _crt_time;
    uint16      _crt_date;
    uint16      _lst_acce_date;
    uint16      fst_clus_hi;
    uint16      _lst_wrt_time;
    uint16      _lst_wrt_date;
    uint16      fst_clus_lo;
    uint32      file_size;
} __attribute__((packed, aligned(4))) short_name_entry_t;

typedef struct long_name_entry {
    uint8       order;
    wchar       name1[5];
    uint8       attr;
    uint8       _type;
    uint8       checksum;
    wchar       name2[6];
    uint16      _fst_clus_lo;
    wchar       name3[2];
} __attribute__((packed, aligned(4))) long_name_entry_t;

union dentry {
    short_name_entry_t  sne;
    long_name_entry_t   lne;
};

static struct {
    uint32  first_data_sec;
    uint32  data_sec_cnt;
    uint32  data_clus_cnt;
    uint32  byts_per_clus;

    struct {
        uint16  byts_per_sec;
        uint8   sec_per_clus;
        uint16  rsvd_sec_cnt;
        uint8   fat_cnt;            /* count of FAT regions */
        uint32  hidd_sec;           /* count of hidden sectors */
        uint32  tot_sec;            /* total count of sectors including all regions */
        uint32  fat_sz;             /* count of sectors for a FAT region */
        uint32  root_clus;
    } bpb;

} fat;

static struct entry_cache {
    struct spinlock lock;
    struct dirent entries[ENTRY_CACHE_NUM];
} ecache;

static struct dirent root;
// FAT32 卷只读降级标志：遇到未知写结果、设备不可用或元数据部分写失败时原子置 1
static int fat_vol_ro_fault;

// 查询 FAT32 主卷当前是否已因故障降级为只读状态
int
fat32_readonly(void)
{
    return __atomic_load_n(&fat_vol_ro_fault, __ATOMIC_ACQUIRE);
}

// 统一记录 FAT32 写错误：若属于元数据写错、写结果未知或设备不可用，则将卷切入只读防止状态分叉
static int
fat_write_error(int result, int metadata)
{
    if (result < 0 && (metadata || result == BLK_RES_UNKNOWN || result == BLK_RES_UNAVAIL)) {
        if (!__atomic_exchange_n(&fat_vol_ro_fault, 1, __ATOMIC_ACQ_REL))
            printf("FAT32_READ_ONLY status=%d\n", result);
    }
    return result;
}

// 向上层暴露主卷显式刷盘接口，将底层 FLUSH 结果联动到只读保护状态
int
fat32_sync(void)
{
#if defined(RECBLK) || defined(RECBLK_MODERN)
    return fat_write_error(disk_flush(), 0);
#else
    return disk_flush();
#endif
}

/**
 * Read the Boot Parameter Block.
 * @return  0       if success
 *          -1      if fail
 */
int fat32_init()
{
    #ifdef DEBUG
    printf("[fat32_init] enter!\n");
    #endif
    struct buf *b = bread(0, 0);
    if (!b)
        return -1;
    if (b->data[510] != 0x55 || b->data[511] != 0xaa ||
        strncmp((const char *)b->data + 82, "FAT32", 5)) {
        brelse(b);
        return -1;
    }
    memmove(&fat.bpb.byts_per_sec, b->data + 11, 2);
    fat.bpb.sec_per_clus = b->data[13];
    memmove(&fat.bpb.rsvd_sec_cnt, b->data + 14, 2);
    fat.bpb.fat_cnt = b->data[16];
    memmove(&fat.bpb.hidd_sec, b->data + 28, 4);
    memmove(&fat.bpb.tot_sec, b->data + 32, 4);
    memmove(&fat.bpb.fat_sz, b->data + 36, 4);
    memmove(&fat.bpb.root_clus, b->data + 44, 4);
    brelse(b);

    uint32 per_cluster = fat.bpb.sec_per_clus;
    uint64 first_data = fat.bpb.rsvd_sec_cnt + (uint64)fat.bpb.fat_cnt * fat.bpb.fat_sz;
    if (fat.bpb.byts_per_sec != BSIZE || !per_cluster || per_cluster > 128 ||
        (per_cluster & (per_cluster - 1)) || fat.bpb.rsvd_sec_cnt == 0 ||
        fat.bpb.fat_cnt == 0 || fat.bpb.fat_cnt > 2 || !fat.bpb.fat_sz ||
        first_data >= fat.bpb.tot_sec)
        return -1;

    fat.first_data_sec = first_data;
    fat.data_sec_cnt = fat.bpb.tot_sec - fat.first_data_sec;
    fat.data_clus_cnt = fat.data_sec_cnt / per_cluster;
    fat.byts_per_clus = per_cluster * BSIZE;
    if (fat.data_clus_cnt > FAT32_EOC - 2 ||
        fat.bpb.root_clus < 2 || fat.bpb.root_clus > fat.data_clus_cnt + 1 ||
        (uint64)fat.bpb.fat_sz * (BSIZE / 4) < (uint64)fat.data_clus_cnt + 2)
        return -1;
    initlock(&ecache.lock, "ecache");
    memset(&root, 0, sizeof(root));
    initsleeplock(&root.lock, "entry");
    root.attribute = (ATTR_DIRECTORY | ATTR_SYSTEM);
    root.first_clus = root.cur_clus = fat.bpb.root_clus;
    root.valid = 1;
    root.prev = &root;
    root.next = &root;
    for(struct dirent *de = ecache.entries; de < ecache.entries + ENTRY_CACHE_NUM; de++) {
        de->dev = 0;
        de->valid = 0;
        de->ref = 0;
        de->dirty = 0;
        de->parent = 0;
        de->next = root.next;
        de->prev = &root;
        initsleeplock(&de->lock, "entry");
        root.next->prev = de;
        root.next = de;
    }
    return 0;
}

/**
 * @param   cluster   cluster number starts from 2, which means no 0 and 1
 */
static inline uint32 first_sec_of_clus(uint32 cluster)
{
    return ((cluster - 2) * fat.bpb.sec_per_clus) + fat.first_data_sec;
}

/**
 * For the given number of a data cluster, return the number of the sector in a FAT table.
 * @param   cluster     number of a data cluster
 * @param   fat_num     number of FAT table from 1, shouldn't be larger than bpb::fat_cnt
 */
static inline uint32 fat_sec_of_clus(uint32 cluster, uint8 fat_num)
{
    return fat.bpb.rsvd_sec_cnt + (cluster << 2) / fat.bpb.byts_per_sec + fat.bpb.fat_sz * (fat_num - 1);
}

/**
 * For the given number of a data cluster, return the offest in the corresponding sector in a FAT table.
 * @param   cluster   number of a data cluster
 */
static inline uint32 fat_offset_of_clus(uint32 cluster)
{
    return (cluster << 2) % fat.bpb.byts_per_sec;
}

/**
 * Read the FAT table content corresponded to the given cluster number.
 * @param   cluster     the number of cluster which you want to read its content in FAT table
 */
static int
read_fat(uint32 cluster, uint32 *next)
{
    if (cluster < 2 || cluster > fat.data_clus_cnt + 1)
        return -1;
    struct buf *b = bread(0, fat_sec_of_clus(cluster, 1));
    if (!b)
        return -1;
    *next = *(uint32 *)(b->data + fat_offset_of_clus(cluster)) & 0x0fffffff;
    brelse(b);
    return 0;
}

// Hold the first FAT's buffer throughout the mirror update. It also protects
// the allocation test from competing allocators for entries in this sector.
static int
fat_store(struct buf *primary, uint32 cluster, uint32 content)
{
    uint off = fat_offset_of_clus(cluster);
    uint32 *entry = (uint32 *)(primary->data + off);
    *entry = (*entry & 0xf0000000) | content;
    int result = bwrite(primary);
    for (int copy = 2; result == 0 && copy <= fat.bpb.fat_cnt; ++copy) {
        struct buf *backup = bread(0, fat_sec_of_clus(cluster, copy));
        if (!backup) {
            result = BLK_RES_DENIED;
            break;
        }
        entry = (uint32 *)(backup->data + off);
        *entry = (*entry & 0xf0000000) | content;
        result = bwrite(backup);
        brelse(backup);
    }
    return fat_write_error(result, 1);
}

static int
write_fat(uint32 cluster, uint32 content)
{
    if (fat32_readonly() || cluster < 2 || cluster > fat.data_clus_cnt + 1)
        return -1;
    struct buf *b = bread(0, fat_sec_of_clus(cluster, 1));
    if (!b)
        return -1;
    int result = fat_store(b, cluster, content);
    brelse(b);
    return result;
}

static int
zero_clus(uint32 cluster)
{
    uint32 sec = first_sec_of_clus(cluster);
    for (uint i = 0; i < fat.bpb.sec_per_clus; ++i) {
        struct buf *b = bread(0, sec + i);
        if (!b)
            return -1;
        memset(b->data, 0, BSIZE);
        int result = bwrite(b);
        brelse(b);
        if (fat_write_error(result, 1) < 0)
            return result;
    }
    return 0;
}

// Zero is reserved and represents allocation failure.
static uint32
alloc_clus(uint8 dev)
{
    if (fat32_readonly())
        return 0;
    uint32 entries = BSIZE / sizeof(uint32);
    uint32 end = fat.data_clus_cnt + 1;
    for (uint32 i = 0; i <= end / entries; ++i) {
        struct buf *b = bread(dev, fat.bpb.rsvd_sec_cnt + i);
        if (!b)
            return 0;
        for (uint32 j = i == 0 ? 2 : 0; j < entries && i * entries + j <= end; ++j) {
            if (((uint32 *)b->data)[j] & 0x0fffffff)
                continue;
            uint32 cluster = i * entries + j;
            int result = fat_store(b, cluster, FAT32_EOC + 7);
            brelse(b);
            if (result < 0)
                return 0;
            if (zero_clus(cluster) < 0) {
                if (!fat32_readonly() && write_fat(cluster, 0) < 0)
                    fat_write_error(BLK_RES_UNKNOWN, 1);
                return 0;
            }
            return cluster;
        }
        brelse(b);
    }
    return 0;
}

static int
rw_clus(uint32 cluster, int write, int user, uint64 data, uint off, uint n)
{
    if (cluster < 2 || cluster > fat.data_clus_cnt + 1 ||
        off > fat.byts_per_clus || n > fat.byts_per_clus - off ||
        (write && fat32_readonly()))
        return -1;
    uint tot = 0;
    uint sec = first_sec_of_clus(cluster) + off / BSIZE;
    off %= BSIZE;

    while (tot < n) {
        struct buf *bp = bread(0, sec++);
        if (!bp)
            return tot ? (int)tot : -1;
        uint count = BSIZE - off;
        if (count > n - tot)
            count = n - tot;
        int result;
        if (write) {
            uchar scratch[BSIZE];
            result = either_copyin(scratch, user, data + tot, count);
            if (result == 0) {
                memmove(bp->data + off, scratch, count);
                result = fat_write_error(bwrite(bp), !user);
            }
        } else {
            result = either_copyout(user, data + tot, bp->data + off, count);
        }
        brelse(bp);
        if (result < 0)
            return tot ? (int)tot : result;
        tot += count;
        off = 0;
    }
    return tot;
}

/**
 * for the given entry, relocate the cur_clus field based on the off
 * @param   entry       modify its cur_clus field
 * @param   off         the offset from the beginning of the relative file
 * @param   alloc       whether alloc new cluster when meeting end of FAT chains
 * @return              the offset from the new cur_clus
 */
static int reloc_clus(struct dirent *entry, uint off, int alloc)
{
    uint clus_num = off / fat.byts_per_clus;
    if (clus_num > fat.data_clus_cnt)
        return -2;
    if (clus_num < entry->clus_cnt) {
        entry->cur_clus = entry->first_clus;
        entry->clus_cnt = 0;
    }
    while (clus_num > entry->clus_cnt) {
        uint32 next;
        if (read_fat(entry->cur_clus, &next) < 0)
            return -2;
        if (next >= FAT32_EOC) {
            if (!alloc)
                return -1;
            next = alloc_clus(entry->dev);
            if (!next)
                return -2;
            if (write_fat(entry->cur_clus, next) < 0) {
                if (!fat32_readonly() && write_fat(next, 0) < 0)
                    fat_write_error(BLK_RES_UNKNOWN, 1);
                return -2;
            }
        }
        if (next < 2 || next > fat.data_clus_cnt + 1)
            return -2;
        entry->cur_clus = next;
        entry->clus_cnt++;
    }
    return off % fat.byts_per_clus;
}

/* like the original readi, but "reade" is odd, let alone "writee" */
// Caller must hold entry->lock.
int eread(struct dirent *entry, int user_dst, uint64 dst, uint off, uint n)
{
    if (off > entry->file_size || off + n < off || (entry->attribute & ATTR_DIRECTORY)) {
        return 0;
    }
    if (off + n > entry->file_size) {
        n = entry->file_size - off;
    }

    uint tot, m;
    for (tot = 0; entry->cur_clus < FAT32_EOC && tot < n; tot += m, off += m, dst += m) {
        if (reloc_clus(entry, off, 0) < 0)
            return tot ? (int)tot : -1;
        m = fat.byts_per_clus - off % fat.byts_per_clus;
        if (n - tot < m) {
            m = n - tot;
        }
        int done = rw_clus(entry->cur_clus, 0, user_dst, dst, off % fat.byts_per_clus, m);
        if (done != (int)m)
            return done > 0 ? (int)tot + done : tot ? (int)tot : -1;
    }
    return tot;
}

// Caller must hold entry->lock.
int ewrite(struct dirent *entry, int user_src, uint64 src, uint off, uint n)
{
    if (off > entry->file_size || off + n < off || (uint64)off + n > 0xffffffff
        || (entry->attribute & ATTR_READ_ONLY) || fat32_readonly()) {
        return -1;
    }
    if (!n)
        return 0;
    if (entry->first_clus == 0) {   // so file_size if 0 too, which requests off == 0
        entry->cur_clus = entry->first_clus = alloc_clus(entry->dev);
        if (!entry->first_clus)
            return -1;
        entry->clus_cnt = 0;
        entry->dirty = 1;
    }
    uint tot, m;
    int failure = -1;
    for (tot = 0; tot < n; tot += m, off += m, src += m) {
        if (reloc_clus(entry, off, 1) < 0)
            break;
        m = fat.byts_per_clus - off % fat.byts_per_clus;
        if (n - tot < m) {
            m = n - tot;
        }
        int done = rw_clus(entry->cur_clus, 1, user_src, src, off % fat.byts_per_clus, m);
        if (done != (int)m) {
            if (done > 0) {
                tot += done;
                off += done;
            } else {
                failure = done;
            }
            break;
        }
    }
    if(n > 0) {
        if(off > entry->file_size) {
            entry->file_size = off;
            entry->dirty = 1;
        }
    }
    return tot ? (int)tot : failure;
}

// Returns a dirent struct. If name is given, check ecache. It is difficult to cache entries
// by their whole path. But when parsing a path, we open all the directories through it, 
// which forms a linked list from the final file to the root. Thus, we use the "parent" pointer 
// to recognize whether an entry with the "name" as given is really the file we want in the right path.
// Should never get root by eget, it's easy to understand.
static struct dirent *eget(struct dirent *parent, char *name)
{
    struct dirent *ep;
    acquire(&ecache.lock);
    if (name) {
        for (ep = root.next; ep != &root; ep = ep->next) {          // LRU algo
            if (ep->valid == 1 && ep->parent == parent
                && name_is_equal(ep->filename, name)) {
                if (ep->ref++ == 0) {
                    ep->parent->ref++;
                }
                release(&ecache.lock);
                // edup(ep->parent);
                return ep;
            }
        }
    }
    for (ep = root.prev; ep != &root; ep = ep->prev) {              // LRU algo
        if (ep->ref == 0) {
            ep->ref = 1;
            ep->dev = parent->dev;
            ep->off = 0;
            ep->valid = 0;
            ep->dirty = 0;
            release(&ecache.lock);
            return ep;
        }
    }
    panic("eget: insufficient ecache");
    return 0;
}

// trim ' ' in the head and tail, '.' in head, and test legality
char *formatname(char *name)
{
    static char illegal[] = { '\"', '*', '/', ':', '<', '>', '?', '\\', '|', 0 };
    char *p;
    while (*name == ' ' || *name == '.') { name++; }
    for (p = name; *p; p++) {
        char c = *p;
        if (c < 0x20 || strchr(illegal, c)) {
            return 0;
        }
    }
    while (p-- > name) {
        if (*p != ' ') {
            p[1] = '\0';
            break;
        }
    }
    return name;
}

static void generate_shortname(char *shortname, char *name)
{
    static char illegal[] = { '+', ',', ';', '=', '[', ']', 0 };   // these are legal in l-n-e but not s-n-e
    int i = 0;
    char c, *p = name;
    for (int j = strlen(name) - 1; j >= 0; j--) {
        if (name[j] == '.') {
            p = name + j;
            break;
        }
    }
    while (i < CHAR_SHORT_NAME && (c = *name++)) {
        if (i == 8 && p) {
            if (p + 1 < name) { break; }            // no '.'
            else {
                name = p + 1, p = 0;
                continue;
            }
        }
        if (c == ' ') { continue; }
        if (c == '.') {
            if (name > p) {                    // last '.'
                memset(shortname + i, ' ', 8 - i);
                i = 8, p = 0;
            }
            continue;
        }
        if (c >= 'a' && c <= 'z') {
            c += 'A' - 'a';
        } else {
            if (strchr(illegal, c) != NULL) {
                c = '_';
            }
        }
        shortname[i++] = c;
    }
    while (i < CHAR_SHORT_NAME) {
        shortname[i++] = ' ';
    }
}

uint8 cal_checksum(uchar* shortname)
{
    uint8 sum = 0;
    for (int i = CHAR_SHORT_NAME; i != 0; i--) {
        sum = ((sum & 1) ? 0x80 : 0) + (sum >> 1) + *shortname++;
    }
    return sum;
}

/**
 * Generate an on disk format entry and write to the disk. Caller must hold dp->lock
 * @param   dp          the directory
 * @param   ep          entry to write on disk
 * @param   off         offset int the dp, should be calculated via dirlookup before calling this
 */
int emake(struct dirent *dp, struct dirent *ep, uint off)
{
    if (!(dp->attribute & ATTR_DIRECTORY))
        panic("emake: not dir");
    if (off % sizeof(union dentry))
        panic("emake: not aligned");
    
    if (fat32_readonly())
        return -1;
    union dentry de;
    memset(&de, 0, sizeof(de));
    if (off <= 32) {
        if (off == 0) {
            strncpy(de.sne.name, ".          ", sizeof(de.sne.name));
        } else {
            strncpy(de.sne.name, "..         ", sizeof(de.sne.name));
        }
        de.sne.attr = ATTR_DIRECTORY;
        de.sne.fst_clus_hi = (uint16)(ep->first_clus >> 16);        // first clus high 16 bits
        de.sne.fst_clus_lo = (uint16)(ep->first_clus & 0xffff);       // low 16 bits
        de.sne.file_size = 0;                                       // filesize is updated in eupdate()
        int slot = reloc_clus(dp, off, 1);
        if (slot < 0 || rw_clus(dp->cur_clus, 1, 0, (uint64)&de, slot, sizeof(de)) != sizeof(de))
            return -1;
    } else {
        int entcnt = (strlen(ep->filename) + CHAR_LONG_NAME - 1) / CHAR_LONG_NAME;   // count of l-n-entries, rounds up
        char shortname[CHAR_SHORT_NAME + 1];
        memset(shortname, 0, sizeof(shortname));
        generate_shortname(shortname, ep->filename);
        de.lne.checksum = cal_checksum((uchar *)shortname);
        de.lne.attr = ATTR_LONG_NAME;
        for (int i = entcnt; i > 0; i--) {
            if ((de.lne.order = i) == entcnt) {
                de.lne.order |= LAST_LONG_ENTRY;
            }
            char *p = ep->filename + (i - 1) * CHAR_LONG_NAME;
            uint8 *w = (uint8 *)de.lne.name1;
            int end = 0;
            for (int j = 1; j <= CHAR_LONG_NAME; j++) {
                if (end) {
                    *w++ = 0xff;            // on k210, unaligned reading is illegal
                    *w++ = 0xff;
                } else { 
                    if ((*w++ = *p++) == 0) {
                        end = 1;
                    }
                    *w++ = 0;
                }
                switch (j) {
                    case 5:     w = (uint8 *)de.lne.name2; break;
                    case 11:    w = (uint8 *)de.lne.name3; break;
                }
            }
            int slot = reloc_clus(dp, off, 1);
            if (slot < 0 || rw_clus(dp->cur_clus, 1, 0, (uint64)&de, slot, sizeof(de)) != sizeof(de))
                return fat_write_error(BLK_RES_UNKNOWN, 1);
            off += sizeof(de);
        }
        memset(&de, 0, sizeof(de));
        strncpy(de.sne.name, shortname, sizeof(de.sne.name));
        de.sne.attr = ep->attribute;
        de.sne.fst_clus_hi = (uint16)(ep->first_clus >> 16);      // first clus high 16 bits
        de.sne.fst_clus_lo = (uint16)(ep->first_clus & 0xffff);     // low 16 bits
        de.sne.file_size = ep->file_size;                         // filesize is updated in eupdate()
        int slot = reloc_clus(dp, off, 1);
        if (slot < 0 || rw_clus(dp->cur_clus, 1, 0, (uint64)&de, slot, sizeof(de)) != sizeof(de))
            return -1;
    }
    return 0;
}

/**
 * Allocate an entry on disk. Caller must hold dp->lock.
 */
struct dirent *ealloc(struct dirent *dp, char *name, int attr)
{
    if (!(dp->attribute & ATTR_DIRECTORY)) {
        panic("ealloc not dir");
    }
    if (dp->valid != 1 || fat32_readonly() || !(name = formatname(name))) {        // detect illegal character
        return NULL;
    }
    struct dirent *ep;
    uint off = 0;
    if ((ep = dirlookup(dp, name, &off)) != 0) {      // entry exists
        return ep;
    }
    if (off == ~0U)
        return NULL;
    ep = eget(dp, name);
    elock(ep);
    ep->attribute = attr;
    ep->file_size = 0;
    ep->first_clus = 0;
    ep->parent = edup(dp);
    ep->off = off;
    ep->clus_cnt = 0;
    ep->cur_clus = 0;
    ep->dirty = 0;
    strncpy(ep->filename, name, FAT32_MAX_FILENAME);
    ep->filename[FAT32_MAX_FILENAME] = '\0';
    if (attr == ATTR_DIRECTORY) {    // generate "." and ".." for ep
        ep->attribute |= ATTR_DIRECTORY;
        ep->cur_clus = ep->first_clus = alloc_clus(dp->dev);
        if (!ep->first_clus || emake(ep, ep, 0) < 0 || emake(ep, dp, 32) < 0)
            goto failed;
    } else {
        ep->attribute |= ATTR_ARCHIVE;
    }
    if (emake(dp, ep, off) < 0)
        goto failed;
    ep->valid = 1;
    eunlock(ep);
    return ep;

failed:
    if (ep->first_clus && !fat32_readonly())
        etrunc(ep);
    ep->parent = 0;
    eunlock(ep);
    eput(ep);
    eput(dp);
    return NULL;
}

struct dirent *edup(struct dirent *entry)
{
    if (entry != 0) {
        acquire(&ecache.lock);
        entry->ref++;
        release(&ecache.lock);
    }
    return entry;
}

// Only update filesize and first cluster in this case.
// caller must hold entry->parent->lock
int
eupdate(struct dirent *entry)
{
    if (!entry->dirty || entry->valid != 1)
        return 0;
    struct dirent *parent = entry->parent;
    union dentry first;
    int slot = reloc_clus(parent, entry->off, 0);
    if (slot < 0 || rw_clus(parent->cur_clus, 0, 0, (uint64)&first, slot, sizeof(first)) != sizeof(first))
        return fat_write_error(BLK_RES_UNKNOWN, 1);
    union dentry de;
    uint count = first.lne.attr == ATTR_LONG_NAME ? first.lne.order & ~LAST_LONG_ENTRY : 0;
    if (count > 20)
        return fat_write_error(BLK_RES_UNKNOWN, 1);
    slot = reloc_clus(parent, entry->off + (count << 5), 0);
    if (slot < 0 || rw_clus(parent->cur_clus, 0, 0, (uint64)&de, slot, sizeof(de)) != sizeof(de))
        return fat_write_error(BLK_RES_UNKNOWN, 1);
    de.sne.fst_clus_hi = (uint16)(entry->first_clus >> 16);
    de.sne.fst_clus_lo = (uint16)(entry->first_clus & 0xffff);
    de.sne.file_size = entry->file_size;
    if (rw_clus(parent->cur_clus, 1, 0, (uint64)&de, slot, sizeof(de)) != sizeof(de))
        return fat_write_error(BLK_RES_UNKNOWN, 1);
    entry->dirty = 0;
    return 0;
}

int
eremove(struct dirent *entry)
{
    if (entry->valid != 1 || !entry->parent || fat32_readonly())
        return -1;
    struct dirent *parent = entry->parent;
    union dentry first;
    int slot = reloc_clus(parent, entry->off, 0);
    if (slot < 0 || rw_clus(parent->cur_clus, 0, 0, (uint64)&first, slot, sizeof(first)) != sizeof(first))
        return -1;
    int count = first.lne.attr == ATTR_LONG_NAME ? first.lne.order & ~LAST_LONG_ENTRY : 0;
    if (count > 20)
        return -1;
    uint8 flag = EMPTY_ENTRY;
    for (int i = 0; i <= count; ++i) {
        slot = reloc_clus(parent, entry->off + 32 * i, 0);
        if (slot < 0 || rw_clus(parent->cur_clus, 1, 0, (uint64)&flag, slot, 1) != 1)
            return fat_write_error(BLK_RES_UNKNOWN, 1);
    }
    entry->valid = -1;
    return 0;
}

int
etrunc(struct dirent *entry)
{
    if (fat32_readonly())
        return -1;
    uint remaining = fat.data_clus_cnt;
    for (uint32 clus = entry->first_clus; clus >= 2 && clus < FAT32_EOC;) {
        uint32 next;
        if (!remaining-- || read_fat(clus, &next) < 0 || write_fat(clus, 0) < 0)
            return fat_write_error(BLK_RES_UNKNOWN, 1);
        clus = next;
    }
    entry->file_size = 0;
    entry->first_clus = 0;
    entry->cur_clus = 0;
    entry->clus_cnt = 0;
    entry->dirty = 1;
    return 0;
}

void elock(struct dirent *entry)
{
    if (entry == 0 || entry->ref < 1)
        panic("elock");
    acquiresleep(&entry->lock);
}

void eunlock(struct dirent *entry)
{
    if (entry == 0 || !holdingsleep(&entry->lock) || entry->ref < 1)
        panic("eunlock");
    releasesleep(&entry->lock);
}

void eput(struct dirent *entry)
{
    acquire(&ecache.lock);
    if (entry != &root && entry->valid != 0 && entry->ref == 1) {
        // ref == 1 means no other process can have entry locked,
        // so this acquiresleep() won't block (or deadlock).
        acquiresleep(&entry->lock);
        entry->next->prev = entry->prev;
        entry->prev->next = entry->next;
        entry->next = root.next;
        entry->prev = &root;
        root.next->prev = entry;
        root.next = entry;
        release(&ecache.lock);
        if (entry->valid == -1) {       // this means some one has called eremove()
            etrunc(entry);
        } else {
            elock(entry->parent);
            eupdate(entry);
            eunlock(entry->parent);
        }
        releasesleep(&entry->lock);

        // Once entry->ref decreases down to 0, we can't guarantee the entry->parent field remains unchanged.
        // Because eget() may take the entry away and write it.
        struct dirent *eparent = entry->parent;
        acquire(&ecache.lock);
        entry->ref--;
        release(&ecache.lock);
        if (entry->ref == 0) {
            eput(eparent);
        }
        return;
    }
    entry->ref--;
    release(&ecache.lock);
}

void estat(struct dirent *de, struct stat *st)
{
    strncpy(st->name, de->filename, STAT_MAX_NAME);
    st->type = (de->attribute & ATTR_DIRECTORY) ? T_DIR : T_FILE;
    st->dev = de->dev;
    st->size = de->file_size;
}

/**
 * Read filename from directory entry.
 * @param   buffer      pointer to the array that stores the name
 * @param   raw_entry   pointer to the entry in a sector buffer
 * @param   islong      if non-zero, read as l-n-e, otherwise s-n-e.
 */
static void read_entry_name(char *buffer, union dentry *d)
{
    if (d->lne.attr == ATTR_LONG_NAME) {                       // long entry branch
        wchar temp[NELEM(d->lne.name1)];
        memmove(temp, d->lne.name1, sizeof(temp));
        snstr(buffer, temp, NELEM(d->lne.name1));
        buffer += NELEM(d->lne.name1);
        snstr(buffer, d->lne.name2, NELEM(d->lne.name2));
        buffer += NELEM(d->lne.name2);
        snstr(buffer, d->lne.name3, NELEM(d->lne.name3));
    } else {
        memset(buffer, 0, CHAR_SHORT_NAME + 2); // extension separator and NUL
        int i = 0;
        for (; i < 8 && d->sne.name[i] != ' '; ++i) {
            char c = d->sne.name[i];
            buffer[i] = (d->sne._nt_res & 8) && c >= 'A' && c <= 'Z' ? c + 'a' - 'A' : c;
        }
        if (d->sne.name[8] != ' ')
            buffer[i++] = '.';
        for (int j = 8; j < CHAR_SHORT_NAME && d->sne.name[j] != ' '; ++j) {
            char c = d->sne.name[j];
            buffer[i++] = (d->sne._nt_res & 16) && c >= 'A' && c <= 'Z' ? c + 'a' - 'A' : c;
        }
    }
}

/**
 * Read entry_info from directory entry.
 * @param   entry       pointer to the structure that stores the entry info
 * @param   raw_entry   pointer to the entry in a sector buffer
 */
static void read_entry_info(struct dirent *entry, union dentry *d)
{
    entry->attribute = d->sne.attr;
    entry->first_clus = ((uint32)d->sne.fst_clus_hi << 16) | d->sne.fst_clus_lo;
    entry->file_size = d->sne.file_size;
    entry->cur_clus = entry->first_clus;
    entry->clus_cnt = 0;
}

/**
 * Read a directory from off, parse the next entry(ies) associated with one file, or find empty entry slots.
 * Caller must hold dp->lock.
 * @param   dp      the directory
 * @param   ep      the struct to be written with info
 * @param   off     offset off the directory
 * @param   count   to write the count of entries
 * @return  -1      meet the end of dir
 *          0       find empty slots
 *          1       find a file with all its entries
 */
int enext(struct dirent *dp, struct dirent *ep, uint off, int *count)
{
    if (!(dp->attribute & ATTR_DIRECTORY))
        panic("enext not dir");
    if (ep->valid)
        panic("enext ep valid");
    if (off % 32)
        panic("enext not align");
    if (dp->valid != 1) { return -1; }

    union dentry de;
    int empty = 0;
    int remaining = 0;
    *count = 0;
    memset(ep->filename, 0, FAT32_MAX_FILENAME + 1);
    int slot;
    for (; (slot = reloc_clus(dp, off, 0)) >= 0; off += 32) {
        if (rw_clus(dp->cur_clus, 0, 0, (uint64)&de, slot, 32) != 32)
            return -2;
        if (de.lne.order == END_OF_ENTRY)
            return -1;
        if (de.lne.order == EMPTY_ENTRY) {
            if (remaining)
                return -2;
            empty++;
            continue;
        }
        if (empty) {
            *count = empty;
            return 0;
        }
        if (de.lne.attr == ATTR_LONG_NAME) {
            int index = de.lne.order & ~LAST_LONG_ENTRY;
            if (index < 1 || index > 20 || (index - 1) * CHAR_LONG_NAME >= FAT32_MAX_FILENAME)
                return -2;
            if (de.lne.order & LAST_LONG_ENTRY) {
                remaining = index;
                *count = index + 1;
            }
            if (index != remaining--)
                return -2;
            // A 260-byte FAT long name is read into the maximum-length cache slot.
            char part[CHAR_LONG_NAME] = {0};
            read_entry_name(part, &de);
            int base = (index - 1) * CHAR_LONG_NAME;
            int length = FAT32_MAX_FILENAME - base;
            if (length > CHAR_LONG_NAME)
                length = CHAR_LONG_NAME;
            memmove(ep->filename + base, part, length);
        } else {
            if (remaining)
                return -2;
            if (!*count) {
                *count = 1;
                read_entry_name(ep->filename, &de);
            }
            read_entry_info(ep, &de);
            return 1;
        }
    }
    return slot;
}

/**
 * Seacher for the entry in a directory and return a structure. Besides, record the offset of
 * some continuous empty slots that can fit the length of filename.
 * Caller must hold entry->lock.
 * @param   dp          entry of a directory file
 * @param   filename    target filename
 * @param   poff        offset of proper empty entry slots from the beginning of the dir
 */
struct dirent *dirlookup(struct dirent *dp, char *filename, uint *poff)
{
    if (!(dp->attribute & ATTR_DIRECTORY))
        panic("dirlookup not DIR");
    if (strncmp(filename, ".", FAT32_MAX_FILENAME) == 0) {
        return edup(dp);
    } else if (strncmp(filename, "..", FAT32_MAX_FILENAME) == 0) {
        if (dp == &root) {
            return edup(&root);
        }
        return edup(dp->parent);
    }
    if (dp->valid != 1) {
        return NULL;
    }
    struct dirent *ep = eget(dp, filename);
    if (ep->valid == 1) { return ep; }                               // ecache hits

    int len = strlen(filename);
    int entcnt = (len + CHAR_LONG_NAME - 1) / CHAR_LONG_NAME + 1;   // count of l-n-entries, rounds up. plus s-n-e
    int count = 0;
    int type;
    uint off = 0;
    reloc_clus(dp, 0, 0);
    while ((type = enext(dp, ep, off, &count)) >= 0) {
        if (type == 0) {
            if (poff && count >= entcnt) {
                *poff = off;
                poff = 0;
            }
        } else if (name_is_equal(filename, ep->filename)) {
            ep->parent = edup(dp);
            ep->off = off;
            ep->valid = 1;
            return ep;
        }
        off += count << 5;
    }
    if (poff)
        *poff = type == -2 ? ~0U : off;
    eput(ep);
    return NULL;
}

static char *skipelem(char *path, char *name)
{
    while (*path == '/') {
        path++;
    }
    if (*path == 0) { return NULL; }
    char *s = path;
    while (*path != '/' && *path != 0) {
        path++;
    }
    int len = path - s;
    if (len > FAT32_MAX_FILENAME) {
        len = FAT32_MAX_FILENAME;
    }
    name[len] = 0;
    memmove(name, s, len);
    while (*path == '/') {
        path++;
    }
    return path;
}

// FAT32 version of namex in xv6's original file system.
static struct dirent *lookup_path(char *path, int parent, char *name)
{
    struct dirent *entry, *next;
    if (*path == '/') {
        entry = edup(&root);
    } else if (*path != '\0') {
        entry = edup(myproc()->cwd);
    } else {
        return NULL;
    }
    if (!entry)
        return NULL;
    while ((path = skipelem(path, name)) != 0) {
        elock(entry);
        if (!(entry->attribute & ATTR_DIRECTORY)) {
            eunlock(entry);
            eput(entry);
            return NULL;
        }
        if (parent && *path == '\0') {
            eunlock(entry);
            return entry;
        }
        if ((next = dirlookup(entry, name, 0)) == 0) {
            eunlock(entry);
            eput(entry);
            return NULL;
        }
        eunlock(entry);
        eput(entry);
        entry = next;
    }
    if (parent) {
        eput(entry);
        return NULL;
    }
    return entry;
}

struct dirent *ename(char *path)
{
    char name[FAT32_MAX_FILENAME + 1];
    return lookup_path(path, 0, name);
}

struct dirent *enameparent(char *path, char *name)
{
    return lookup_path(path, 1, name);
}
