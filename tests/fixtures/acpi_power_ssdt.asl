// SPDX-License-Identifier: Apache-2.0
// Compile together with the DSDT using iasl -tc -e acpi_power_dsdt.aml.
DefinitionBlock ("", "SSDT", 2, "XJ380", "PWREXTRA", 1)
{
    External (PCNT, IntObj)
    External (STEP, FieldUnitObj)
    External (\_SB.EC0.TEST, FieldUnitObj)
    External (\_SB.EC0.READ, FieldUnitObj)
    Method (XPTS, 1, Serialized)
    {
        If (Arg0 != 5) { Fatal (0, 1, Arg0) }
        Increment (PCNT)
        \_SB.EC0.TEST = 0xA5
        If (\_SB.EC0.READ != 0x5A) { Fatal (0, 2, Zero) }
        STEP = 0x55
    }
}
