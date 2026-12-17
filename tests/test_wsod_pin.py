"""Exercise actual VFS crash-file ownership, sealing, aliases and device identity."""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest
from test_ahci_flush import function
ROOT = Path(__file__).resolve().parents[1]


class WsodPinTests(unittest.TestCase):
    def test_production_pin_and_access(self):
        source = (ROOT / 'OpenXJ380/driver/fs/vfs/vfs.cpp').read_text()
        start = source.index('static vfs_node_t wsod_pinned_file;')
        stop = source.index('bool vfs_check_access(', start)
        body = source[start:stop] + function(source, 'bool vfs_check_access(')
        prefix = r'''#include <cassert>
#include <cstdint>
#include <cerrno>
struct thread_control_block { uint64_t tid; };
using tcb_t = thread_control_block *;
struct vfs_node { unsigned type, refcount, fsid; uint64_t dev, inode; };
using vfs_node_t = vfs_node *;
constexpr unsigned file_dir=2, file_symlink=16, file_block=4;
enum ImeFileOperation { IME_FILE_READ, IME_FILE_WRITE, IME_FILE_REMOVE, IME_FILE_MOUNT,
    IME_FILE_LOOKUP, IME_FILE_LIST, IME_FILE_STAT, IME_FILE_READ_WRITE };
static tcb_t current;
static unsigned lock_depth;
static int last_error;
static bool readonly;
tcb_t get_current_task() { assert(!lock_depth); return current; }
void vfs_child_lock() { assert(!lock_depth); ++lock_depth; }
void vfs_child_unlock() { assert(lock_depth==1); --lock_depth; }
void permissions_clear_file_error() { last_error=0; }
void permissions_set_file_error(int error) { last_error=error; }
int permissions_file_error() { return last_error; }
bool ime_vfs_access(vfs_node_t,const char *,ImeFileOperation) { assert(!lock_depth); return true; }
bool vfs_is_readonly(vfs_node_t) { return readonly; }
'''
        main = r'''
int main() {
    thread_control_block first{42}, second{43}; current=&first;
    vfs_node file{1,2,7,100,55}, alias=file, other_disk=file;
    assert(vfs_wsod_pin(nullptr)==-EINVAL);
    file.refcount=3; assert(vfs_wsod_pin(&file)==-EBUSY); file.refcount=2;
    current=nullptr; assert(vfs_wsod_pin(&file)==-EINVAL); current=&first;
    assert(vfs_wsod_pin(&file)==0 && file.refcount==2);
    assert(vfs_check_access(&file,nullptr,IME_FILE_WRITE));
    current=&second;
    for (int operation : {IME_FILE_WRITE,IME_FILE_READ_WRITE,IME_FILE_REMOVE}) {
        assert(!vfs_check_access(&file,nullptr,operation) && last_error==EBUSY);
        assert(!vfs_check_access(&alias,nullptr,operation) && last_error==EBUSY);
    }
    assert(vfs_check_access(&file,nullptr,IME_FILE_READ));
    other_disk.dev=101; assert(vfs_check_access(&other_disk,nullptr,IME_FILE_WRITE));
    assert(vfs_wsod_pin(&other_disk)==-EBUSY);
    current=&first; assert(vfs_check_access(&file,nullptr,IME_FILE_WRITE));
    ++first.tid; assert(!vfs_check_access(&file,nullptr,IME_FILE_WRITE)); --first.tid;
    readonly=true; assert(!vfs_check_access(&file,nullptr,IME_FILE_WRITE) && last_error==EROFS); readonly=false;
    vfs_wsod_seal(); assert(!vfs_check_access(&file,nullptr,IME_FILE_WRITE) && last_error==EBUSY);
    assert(!vfs_check_access(&alias,nullptr,IME_FILE_REMOVE));
    assert(!lock_depth);
}
'''
        with tempfile.TemporaryDirectory(prefix='xj380-wsod-pin-') as directory:
            work = Path(directory)
            unit = work / 'pin.cpp'
            unit.write_text(prefix.replace('#include <cassert>', '#include <cassert>\n#include <initializer_list>') + body + main)
            binary = work / 'pin'
            subprocess.run([os.environ.get('CXX','g++'), '-std=c++17', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
                            '-Wno-unused-parameter', '-fsanitize=address,undefined', '-fno-pie', '-no-pie',
                            str(unit), '-o', str(binary)], check=True, timeout=30)
            subprocess.run([str(binary)], check=True, timeout=10)


if __name__ == '__main__': unittest.main()
