// SPDX-License-Identifier: Apache-2.0
// QEMU SSDT. Write one mode byte to COM2 to change the firmware's readings.
// 0 = on battery, 1 = charging, 2 = full, 3 = absent, 4 = unavailable, 5 = two packs.
DefinitionBlock ("", "SSDT", 2, "RLFNT", "PWRTEST", 1)
{
    Scope (\_SB)
    {
        Name (MODE, One)
        Name (REGS, Zero)
        // Test the orphan _REG path without relying on modeled EC hardware.
        Device (EC00)
        {
            Name (_HID, EisaId ("PNP0C09"))
            Name (_CRS, ResourceTemplate ()
            {
                FixedIO (0x0300, 1)
                FixedIO (0x0301, 1)
            })
            Method (_REG, 2, Serialized)
            {
                If ((Arg0 == 3) && (Arg1 == One)) { Increment (REGS) }
            }
        }
        Device (ACAD)
        {
            Name (_HID, "ACPI0003")
            OperationRegion (UART, SystemIO, 0x02F8, 8)
            Field (UART, ByteAcc, NoLock, Preserve)
            {
                DATA, 8,                        // Receive data
                IENA, 8,                        // Interrupt enable
                FIFO, 8,                        // FIFO control
                CTRL, 8,                        // Line control
                Offset (5),
                STAT, 8                         // Line status, bit 0 is data ready
            }
            Method (_INI, 0, NotSerialized)
            {
                CTRL = 3
                IENA = 0
                FIFO = 1
            }
            Method (_PSR, 0, Serialized)
            {
                // The EC's orphan _REG must execute once before battery discovery.
                If (REGS != One) { Return (2) }
                If (STAT & One)
                {
                    MODE = DATA
                }
                If ((MODE == One) || (MODE == 2) || (MODE == 3))
                {
                    Return (One)
                }
                Return (Zero)
            }
        }
        Device (BAT0)
        {
            Name (_HID, EisaId ("PNP0C0A"))
            Method (_STA, 0, NotSerialized)
            {
                If (MODE == 3) { Return (0x0F) }
                Return (0x1F)
            }
            Name (_BIX, Package ()
            {
                0, 0, 52000, 50000, 1, 11400, 5000, 2500, 75, 98000,
                1000, 100, 1000, 100, 100, 100, "Relief QA", "001", "LION", "QEMU"
            })
            Method (_BST, 0, Serialized)
            {
                Switch (ToInteger (MODE))
                {
                    Case (One) { Return (Package () { 2, 19500, 39000, 11780 }) }
                    Case (2) { Return (Package () { 0, 0, 50000, 11800 }) }
                    Case (4)
                    {
                        Return (Package () { 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF })
                    }
                    Default { Return (Package () { 1, 11000, 31500, 11400 }) }
                }
            }
        }
        Device (BAT1)
        {
            Name (_HID, EisaId ("PNP0C0A"))
            Method (_STA, 0, NotSerialized)
            {
                If (MODE == 5) { Return (0x1F) }
                Return (0x0F)
            }
            Name (_BIF, Package ()
            {
                1, 2400, 2000, 1, 11000, 200, 100, 10, 10,
                "Auxiliary QA", "002", "LION", "QEMU"
            })
            Name (_BST, Package () { 5, 800, 400, 10950 })
        }
    }
}
