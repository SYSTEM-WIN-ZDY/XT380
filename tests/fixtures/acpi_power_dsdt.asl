// SPDX-License-Identifier: Apache-2.0
// Compile with: iasl -tc acpi_power_dsdt.asl
DefinitionBlock ("", "DSDT", 2, "XJ380", "PWRTEST", 1)
{
    External (XPTS, MethodObj) // One argument, implemented in the SSDT fixture.
    Name (_S0, Package (2) { 0, 0 })
    Name (_S5, Package (2) { 5, 6 })
    Name (PCNT, Zero)
    OperationRegion (MARK, SystemIO, 0x700, 1)
    Field (MARK, ByteAcc, NoLock, Preserve) { STEP, 8 }
    Scope (\_SB)
    {
        Device (EC0)
        {
            Name (_HID, EisaId ("PNP0C09"))
            Name (_UID, Zero)
            Name (_GLK, One)
            Name (_CRS, ResourceTemplate ()
            {
                IO (Decode16, 0x62, 0x62, 1, 1)
                IO (Decode16, 0x66, 0x66, 1, 1)
            })
            OperationRegion (ERAM, EmbeddedControl, 0, 0x100)
            Field (ERAM, ByteAcc, Lock, Preserve)
            {
                Offset (0x20), TEST, 8, READ, 8
            }
            Method (_REG, 2)
            {
                If (Arg0 == 3) { STEP = Arg1 }
            }
            Method (_Q42, 0)
            {
                If (READ == 0x5A) { STEP = 0x42 }
            }
        }
    }
    Method (_PTS, 1, Serialized)
    {
        XPTS (Arg0)
    }
}
