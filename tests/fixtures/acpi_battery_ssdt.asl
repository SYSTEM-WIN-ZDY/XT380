// SPDX-License-Identifier: Apache-2.0
// Compile with: iasl -on -vw 6105 -vw 6106 -vw 3144 -p acpi_battery_ssdt -tc acpi_battery_ssdt.asl
// The ignored diagnostics describe intentionally malformed return packages.
DefinitionBlock ("", "SSDT", 2, "XJ380", "BATTEST", 1)
{
    Name (BPRE, One)
    Name (BCAP, 55)
    Name (BFUL, 100)
    Name (BUNT, Zero)
    Name (BVLT, 11000)
    Name (BSTA, One)
    Name (BMOD, Zero)
    Name (BSEC, Zero)
    Name (SCAP, 50)
    Name (SFUL, 100)
    Name (SUNT, One)
    Name (SVLT, 22000)
    Name (BDLY, Zero)
    Name (BRUN, Zero)
    Name (BCNT, Zero)

    Scope (\_SB)
    {
        Device (BAT0)
        {
            Name (_HID, EisaId ("PNP0C0A"))
            Name (_UID, Zero)
            Method (_STA, 0)
            {
                If (BPRE == 2) { Divide (One, Subtract (BPRE, 2), Local0, Local1) }
                If (BPRE) { Return (0x1F) }
                Return (0x0F)
            }
            Method (_BIX, 0)
            {
                If (BMOD == 1 || BMOD == 2) { Return (Package (1) { Zero }) }
                Return (Package (20)
                {
                    Zero, BUNT, 100, BFUL, One, BVLT, 20, 10,
                    100, 1000, 1000, 1000, 1000, 1000, One, One,
                    "XJ380 Battery", "TEST0000", "Li-ion", "XJ380"
                })
            }
            Method (_BIF, 0)
            {
                If (BMOD == 2) { Return (Package (1) { Zero }) }
                Return (Package (13)
                {
                    BUNT, 100, BFUL, One, BVLT, 20, 10, One, One,
                    "XJ380 Battery", "TEST0000", "Li-ion", "XJ380"
                })
            }
            Method (_BST, 0, Serialized)
            {
                Increment (BCNT)
                If (BDLY)
                {
                    BRUN = One
                    Sleep (BDLY)
                    BRUN = Zero
                }
                If (BMOD == 3) { Return (Package (2) { One, Zero }) }
                Return (Package (4) { BSTA, 10, BCAP, BVLT })
            }
        }
        Device (BAT1)
        {
            Name (_HID, EisaId ("PNP0C0A"))
            Name (_UID, One)
            Method (_STA, 0)
            {
                If (BSEC) { Return (0x1F) }
                Return (0x0F)
            }
            // Exercise a named information Package with explicit relative
            // paths. Its scope differs from a Package returned by a method.
            Name (_BIF, Package (13)
            {
                ^^SUNT, 100, ^^SFUL, One, ^^SVLT, 20, 10, One, One,
                "XJ380 Second Battery", "TEST0001", "Li-ion", "XJ380"
            })
            Method (_BST, 0)
            {
                Return (Package (4) { One, 10, SCAP, SVLT })
            }
        }
    }

    // Test-only controls: mutate a real AML object then deliver a real Notify.
    Method (BSET, 3, Serialized)
    {
        Switch (ToInteger (Arg0))
        {
            Case (0) { BPRE = Arg1 }
            Case (1) { BCAP = Arg1 }
            Case (2) { BFUL = Arg1 }
            Case (3) { BUNT = Arg1 }
            Case (4) { BVLT = Arg1 }
            Case (5) { BSTA = Arg1 }
            Case (6) { BMOD = Arg1 }
            Case (7) { BSEC = Arg1 }
            Case (8) { SCAP = Arg1 }
            Case (9) { SFUL = Arg1 }
            Case (10) { SUNT = Arg1 }
            Case (11) { SVLT = Arg1 }
            Case (12) { BDLY = Arg1 }
        }
        Notify (\_SB.BAT0, Arg2)
    }
}
