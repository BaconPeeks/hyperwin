/* The phone's battery and charger as Windows' own ACPI battery (cmbatt) and AC adapter. The app writes eight words
 * into the shared window (include/hw_abi.h HW_BATTERY, app BatteryBridge.kt): magic "HBAT", state (1 discharging,
 * 2 charging, 4 critical), remaining mWh, rate mW, voltage mV, full mWh, design mWh, charger connected.
 * Nothing notifies: Windows asks when it wants to know. An app that writes no magic gives Windows no battery. */
DefinitionBlock ("", "SSDT", 2, "HYPRWN", "HWBATT", 1)
{
    Scope (\_SB)
    {
        OperationRegion (HBAT, SystemMemory, 0x137C00000, 0x20)
        Field (HBAT, DWordAcc, NoLock, Preserve)
        {
            MAGC, 32, STAT, 32, REMN, 32, RATE, 32, VOLT, 32, FULL, 32, DSGN, 32, ACON, 32
        }

        Device (BAT0)
        {
            Name (_HID, EisaId ("PNP0C0A"))
            Name (_UID, Zero)

            Method (_STA, 0, NotSerialized)
            {
                If ((MAGC == 0x54414248))
                {
                    Return (0x1F)
                }
                Return (Zero)
            }

            Method (_BIF, 0, Serialized)
            {
                Name (INFO, Package (13)
                {
                    Zero,           /* mW and mWh */
                    Zero, Zero,     /* design and last full capacity */
                    One,            /* rechargeable */
                    3850,           /* design voltage, mV */
                    Zero, Zero,     /* warning and low capacity */
                    One, One,
                    "Phone battery", "1", "LION", "HyperWin"
                })
                INFO [1] = DSGN
                INFO [2] = FULL
                INFO [5] = (DSGN / 10)
                INFO [6] = (DSGN / 20)
                Return (INFO)
            }

            Method (_BST, 0, Serialized)
            {
                Name (NOW, Package (4) { Zero, Zero, Zero, Zero })
                NOW [0] = STAT
                NOW [1] = RATE
                NOW [2] = REMN
                NOW [3] = VOLT
                Return (NOW)
            }
        }

        Device (ADP0)
        {
            Name (_HID, "ACPI0003")
            Name (_UID, Zero)

            Method (_STA, 0, NotSerialized)
            {
                If ((MAGC == 0x54414248))
                {
                    Return (0x0F)
                }
                Return (Zero)
            }

            Method (_PSR, 0, NotSerialized)
            {
                Return (ACON)
            }

            Name (_PCL, Package (1) { \_SB })
        }
    }
}
