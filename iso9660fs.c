#include "types.h"
#include "param.h"
#include "defs.h"
#include "spinlock.h"
#include "sleeplock.h"
#include "file.h"
#include "fs.h"
#include "mmu.h"
#include "x86.h"
#include "proc.h"
#include "stat.h"
#include "buf.h"
#include "memlayout.h"
#include "iso9660.h"

#define CDROM_DEV 2           // the ISO image is attached as the third IDE disk

// Directory that contains the mount point; ".." of the ISO root leads there.
static struct inode *iso_mount_parent;

  static void 
read_block_range(char* dst, uint start_block, uint count) {
  for (int block=start_block;block<start_block+count;block++) {
      struct buf *bp = bread(CDROM_DEV, block);
      memmove(dst,bp->data,BSIZE);
      brelse(bp);
      dst+=BSIZE;
  }
}

// Copy n bytes starting at byte address addr on the ISO image into dst,
// going through the buffer cache one 512-byte block at a time.
  static void
read_bytes(char* dst, uint addr, uint n)
{
  while (n > 0) {
    struct buf *bp = bread(CDROM_DEV, addr / BSIZE);
    uint off = addr % BSIZE;
    uint m = BSIZE - off;
    if (m > n)
      m = n;
    memmove(dst, bp->data + off, m);
    brelse(bp);
    dst += m;
    addr += m;
    n -= m;
  }
}

// Location (byte address) and size of the root directory, from the
// primary volume descriptor in ISO sector 16.
  static void
root_directory(uint *extent_addr, uint *size)
{
  static struct iso9660_pvd_s pvd;
  read_bytes((char*)&pvd, ISO_PVD_SECTOR * ISO_BLOCKSIZE, sizeof(pvd));
  // iso733 fields hold the value twice (little-endian, then big-endian):
  // the low 32 bits are the little-endian copy.
  *extent_addr = (uint)pvd.root_directory_record.extent * ISO_BLOCKSIZE;
  *size = (uint)pvd.root_directory_record.size;
}

// There are no inodes in ISO9660: all metadata lives in the directory
// record. So the "inode number" of a file is the byte address of its
// directory record on the image, and ipopulate reads that record.
  void
iso9660fs_ipopulate(struct inode* ip)
{
  struct iso9660_dir_s entry;
  read_bytes((char*)&entry, ip->inum, sizeof(entry));

  ip->type = (entry.file_flags & ISO_DIRECTORY) ? T_DIR : T_FILE;
  ip->major = 0;
  ip->minor = 0;
  ip->nlink = 1;
  ip->size = (uint)entry.size;
  ip->addrs[0] = (uint)entry.extent * ISO_BLOCKSIZE;  // where the contents start
  ip->mounted_dev = 0;
  ip->mount_parent = 0;

  // Inside the image, ".." of a top-level directory is the ISO root's own
  // record, whose ".." is itself again. Give that root directory the mount
  // point's parent, so "cd .." can walk back out of the mounted image.
  uint root_addr, root_size;
  root_directory(&root_addr, &root_size);
  if (ip->type == T_DIR && ip->addrs[0] == root_addr)
    ip->mount_parent = iso_mount_parent;

  ip->flags |= I_VALID;
}

  void
iso9660fs_iupdate(struct inode* ip)
{
}

  static int
iso9660fs_writei(struct inode* ip, char* buf, uint offset, uint count)
{
  return -1;   // read-only file system
}

// Convert one ISO9660 directory record (at byte address recaddr) into
// an xv6 struct dirent.
  static void
make_dirent(struct dirent *de, struct iso9660_dir_s *rec, uint recaddr)
{
  int len = rec->filename.len;
  char *name = &rec->filename.str[1];

  memset(de, 0, sizeof(*de));
  de->inum = recaddr;
  if (len == 1 && name[0] == 0) {          // first record: the directory itself
    safestrcpy(de->name, ".", DIRSIZ);
    return;
  }
  if (len == 1 && name[0] == 1) {          // second record: the parent
    safestrcpy(de->name, "..", DIRSIZ);
    return;
  }
  // Hide the ";1" version suffix, and the trailing '.' of names that
  // have no extension (e.g. "README.;1").
  int n = 0;
  while (n < len && name[n] != ';' && n < DIRSIZ - 1)
    n++;
  if (n > 0 && name[n-1] == '.')
    n--;
  memmove(de->name, name, n);
}

// Directory read: the caller sees a sequence of struct dirent; dirent
// number offset/sizeof(struct dirent) is the k-th record of the directory
// whose contents start at byte dir_addr and are dir_size bytes long.
  static int
read_directory(uint dir_addr, uint dir_size, char* dst, uint offset, uint size)
{
  static char sector[ISO_BLOCKSIZE];
  uint want = offset / sizeof(struct dirent);   // index of first record wanted
  uint index = 0;
  int written = 0;

  // Directory records never cross a 2048-byte sector boundary; a zero
  // length byte means "the rest of this sector is padding".
  for (uint sec = 0; sec < dir_size; sec += ISO_BLOCKSIZE) {
    read_bytes(sector, dir_addr + sec, ISO_BLOCKSIZE);
    uint pos = 0;
    while (pos < ISO_BLOCKSIZE) {
      struct iso9660_dir_s *rec = (struct iso9660_dir_s*)(sector + pos);
      if (rec->length == 0)
        break;
      if (index >= want) {
        if (written + sizeof(struct dirent) > size)
          return written;
        make_dirent((struct dirent*)(dst + written), rec, dir_addr + sec + pos);
        written += sizeof(struct dirent);
      }
      index++;
      pos += rec->length;
    }
  }
  return written;
}

  int
iso9660fs_readi(struct inode* ip, char* dst, uint offset, uint size)
{
  if ( ip->type == T_DIR ) {
    // The mount point's inode comes from the xv6 disk, so its inum and
    // addrs mean nothing here: list the ISO root directory instead,
    // found through the primary volume descriptor.
    if (ip->mounted_dev) {
      uint root_addr, root_size;
      root_directory(&root_addr, &root_size);
      return read_directory(root_addr, root_size, dst, offset, size);
    }
    return read_directory(ip->addrs[0], ip->size, dst, offset, size);
  }
  else if ( ip->type == T_FILE) {
    // File contents are one contiguous extent starting at addrs[0].
    if (offset >= ip->size)
      return 0;
    if (size > ip->size - offset)
      size = ip->size - offset;
    read_bytes(dst, ip->addrs[0] + offset, size);
    return size;
  }
  return -1; // return -1 on error
}

struct inode_functions iso9660fs_functions = {
  iso9660fs_ipopulate,
  iso9660fs_iupdate,
  iso9660fs_readi,
  iso9660fs_writei,
};

  void
iso9660fsinit(char * const path, char * device)
{
  static struct iso9660_pvd_s pvd;
  char namebuf[DIRSIZ];

  // Make sure the device really holds an ISO9660 file system.
  read_block_range((char*)&pvd, ISO_PVD_SECTOR * ISO_BLOCKSIZE / BSIZE,
                   ISO_BLOCKSIZE / BSIZE);
  if (memcmp(pvd.id, ISO_STANDARD_ID, 5) != 0) {
    cprintf("mount: %s is not an ISO9660 file system\n", device);
    return;
  }

  begin_op();
  struct inode* mount_point = namei(path);
  if (mount_point) {
    ilock(mount_point);
    if (mount_point->type != T_DIR) {
      cprintf("mount: %s is not a directory\n", path);
      iunlockput(mount_point);
      end_op();
      return;
    }
    // From now on, reads of this directory go to the ISO9660 driver,
    // which lists the image's root directory (see iso9660fs_readi).
    mount_point->i_func = &iso9660fs_functions;
    mount_point->mounted_dev = CDROM_DEV;
    mount_point->mount_parent = nameiparent(path, namebuf);  // for ".."
    iso_mount_parent = mount_point->mount_parent;
    iunlock(mount_point);
  }
  end_op();
}
