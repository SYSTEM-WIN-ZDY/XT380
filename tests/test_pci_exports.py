"""Execute the PCI configuration accessors and their production module exports."""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class PciExportTests(unittest.TestCase):
    def test_virtio_configuration_accessors_are_registered(self):
        source = (ROOT / "OpenXJ380/driver/pci/pci.cpp").read_text()
        accessors = source[source.index("uint32_t pci_read_command("):
                           source.index("uint32_t pci_enumerate_capability_list(")]
        header = (ROOT / "OpenXJ380/include/dlinker.h").read_text()
        export = header[header.index("#define EXPORT_SYMBOL(name)"):
                        header.index("#define EXPORT_SYMBOL_F(")]
        harness = r'''
#include <cassert>
#include <cstdint>
#include <cstring>
struct pci_device_t { unsigned bus, slot, func; };
struct dlfunc_t { const char *name; void *addr; };
constexpr unsigned PCI_COMMAND_PORT = 0xcf8, PCI_DATA_PORT = 0xcfc;
static unsigned address, data;
static void outl(unsigned port, uint32_t value)
{
    if (port == PCI_COMMAND_PORT) address = value;
    else { assert(port == PCI_DATA_PORT); data = value; }
}
static uint32_t inl(unsigned port) { assert(port == PCI_DATA_PORT); return data; }
''' + export + accessors + r'''
int main()
{
    assert(!strcmp(__ksym_pci_read_command.name, "pci_read_command"));
    assert(__ksym_pci_read_command.addr == reinterpret_cast<void *>(pci_read_command));
    assert(!strcmp(__ksym_pci_write_command.name, "pci_write_command"));
    assert(__ksym_pci_write_command.addr == reinterpret_cast<void *>(pci_write_command));
    pci_device_t device{2, 3, 1};
    data = 0x12340000;
    assert(pci_read_command(&device, 7) == data && address == 0x80021904);
    pci_write_command(&device, 4, 0x12340005);
    assert(address == 0x80021904 && data == 0x12340005);
}
'''
        with tempfile.TemporaryDirectory(prefix="xj380-pci-exports-") as directory:
            work = Path(directory)
            (work / "probe.cpp").write_text(harness)
            binary = work / "probe"
            subprocess.run([os.environ.get("CXX", "g++"), "-std=c++17", "-O2", "-Wall", "-Wextra",
                            "-Werror", str(work / "probe.cpp"), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=10)


if __name__ == "__main__":
    unittest.main()
