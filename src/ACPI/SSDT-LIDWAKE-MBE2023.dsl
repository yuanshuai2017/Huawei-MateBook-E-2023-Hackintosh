/*
 * SSDT-LIDWAKE-MBE2023.dsl — Huawei MateBook E 2023 (DRR-WXX)
 * Adds PRW0 + Darwin-gated _PRW (EC GPE 0x6E, S3=3) to \_SB.PC00.LPCB.WTEC.LID0
 * so AppleACPIPlatform arms GPE 0x6E natively for S0ix Deep Idle lid-open wake.
 */
DefinitionBlock ("", "SSDT", 2, "S0IX", "LIDWAKE", 0x00000001)
{
    External (\_SB_.PC00.LPCB.WTEC.LID0, DeviceObj)

    Scope (\_SB_.PC00.LPCB.WTEC.LID0)
    {
        Name (PRW0, Package (0x02) { 0x6E, 0x03 })

        Method (_PRW, 0, NotSerialized)
        {
            If (_OSI ("Darwin"))
            {
                Return (Package (0x02) { 0x6E, 0x03 })
            }

            Return (Package (0x02) { 0x6E, Zero })
        }
    }
}
