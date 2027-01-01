# Kernel Module Limitations

There are several limitations in the design, some are easily solvable and
some not without putting some effort on your side:

- Raw access on some SPI NAND flash chips are disallowed. This is probably
  due to a constraint on the hardware side. 
  
  See `drivers/mtd/nand/spi/skyhigh.c` for more details.

  For these chips, we probably can't do much anyway without writing with
  ECC & data layout in the way they **want** anyway.

- We rely on a raw NAND flash controller. As ChatGPT said - 

  "The driver will attempt to minimize transformation of data/OOB as 
  much as it supports"
  If you use a NAND flash controller that does ECC in its die or transform
  the input before sending it to the NAND flash chip, this driver will
  fail to work.

  I asked ChatGPT -
  "if my NAND controller doesn't transform data bytes or change their
  location and allow bypassing ECC, am I good then?"

  And the answer was - 
  "Yes — if (and only if) your NAND controller truly behaves that way,
  then your design is internally consistent."
  For a NAND flash controller like the one on the Olimex A20 board,
  we're probably fine.

- Some NAND flash chips have a flag of scrambling, due to high possibility
  of data corruption if data is not "randomized" upon write.

  We don't handle those chips - see `src/ctl_dev.c` for more
  details on how to fix this on your setup.

- Although we solve this by hacking a check of a SPI NAND flash chip
  vs raw flash chips, there's no official check for the actual type,
  so we are "fine" for version 6.16.8 of the Linux kernel.

  See `src/ctl_dev.c` for more details on the check we do.

- After a write to a page, new data must written after an eraseblock
  erasure. We cannot allow skipping this, and when I tested on a `nandsim`
  simulation in the QEMU VM, it still required me to run `flash_eraseall`
  on the backing MTD device.

  IMPORTANT: Please take a note of the bad block markers in devices,
  because many vendors mark them as the chip is manufactured, so the
  bad block marks can be gone if not erasing carefully.
