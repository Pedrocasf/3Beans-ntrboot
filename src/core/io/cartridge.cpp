/*
    Copyright 2023-2026 Hydr8gon

    This file is part of 3Beans.

    3Beans is free software: you can redistribute it and/or modify it
    under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    3Beans is distributed in the hope that it will be useful, but
    WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
    General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with 3Beans. If not, see <https://www.gnu.org/licenses/>.
*/

#include <cstring>
#include "../core.h"

const uint16_t Cartridge::ctrClocks[] = { 64, 80, 96, 128, 160, 256, 256, 256 };

Cartridge::Cartridge(Core &core, std::string &cartPath): core(core) {
    // Open a cartridge file if a path was provided
    if (cartPath.empty() || !(cartFile = fopen(cartPath.c_str(), "rb"))) return;
    cfg9CardPower &= ~BIT(0); // Inserted
    fseek(cartFile, 0, SEEK_END);
    cartSize = ftell(cartFile);

    // Treat the cartridge as an NTR image for ntrboot if it doesn't have a CTR NCSD header
    if (readCart(0x100) != 0x4453434E) { // "NCSD"
        // The boot ROM reads an ntrboot FIRM from NTR offset 0x7E00, so present a bare FIRM file there
        ntrImage = true;
        if (readCart(0x0) == 0x4D524946) { // "FIRM"
            ntrFirmBase = 0x7E00;
            cartSize += ntrFirmBase;
        }

        // Use a DS-style chip ID with the ROM size in megabytes, capped at 512MB
        uint32_t sizeMb = std::max<uint64_t>(1, std::min<uint64_t>(0x200, (cartSize + 0xFFFFF) >> 20));
        cartId1 = ((sizeMb - 1) << 8) | 0xC2;
        LOG_INFO("Cartridge is an NTR image%s, and its chip ID is 0x%X\n",
            ntrFirmBase ? " made from a bare ntrboot FIRM" : "", cartId1);
        return;
    }

    // Determine a primary 3DS cartridge ID based on ROM size, from 128MB to 4GB
    if (Settings::cartAutoBoot) core.aes.autoBoot();
    const uint8_t ids[] = { 0x7F, 0xFF, 0xFE, 0xFA, 0xF8, 0xF0 };
    uint8_t idx = 0;
    while ((0x8000000 << idx) < cartSize && idx < 5) idx++;
    cartId1 = 0x900000C2 | (ids[idx] << 8);

    // Determine a secondary 3DS cartridge ID based on comparison bits in newer carts
    uint8_t comp = readCart(0x1FC) >> 16;
    cartId2 = (comp & BIT(0)) ? ((comp >> 1) & 0x3) : 0;

    // Read the cartridge media type and handle saving based on that
    uint8_t type = readCart(0x18C) >> 8;
    if (type == 2) cartId1 |= BIT(27);
    LOG_INFO("Cartridge is type %d, and its IDs are 0x%X and 0x%X\n", type, cartId1, cartId2);
    savePath = cartPath.substr(0, cartPath.rfind('.')) + ".sav";

    // Open a CARD1 save file if it exists
    if (type == 1) {
        if (FILE *saveFile = fopen(savePath.c_str(), "rb")) {
            // Determine a CARD1 save ID based on size, up to 8MB
            fseek(saveFile, 0, SEEK_END);
            saveSize1 = ftell(saveFile);
            uint8_t id = 0;
            while ((1 << id) < saveSize1 && id < 0x17) id++;
            saveId = (id << 16) | 0x22C2;

            // Allocate save data and fill it with the file contents
            saveData = new uint8_t[1 << id];
            memset(saveData, 0xFF, saveSize1);
            fseek(saveFile, 0, SEEK_SET);
            fread(saveData, sizeof(uint8_t), std::min(saveSize1, 1U << id), saveFile);
            saveSize1 = (1 << id);
            fclose(saveFile);
        }
        else {
            // Create a new CARD1 save and assume 512KB size
            saveId = 0x1322C2;
            saveData = new uint8_t[saveSize1 = 0x80000];
            memset(saveData, 0xFF, saveSize1);
        }
        return;
    }

    // Open a CARD2 save file if it exists and set the writable address
    if (type != 2) return;
    saveBase = readCart(0x200) << 9;
    if (FILE *saveFile = fopen(savePath.c_str(), "rb")) {
        // Get the file size and allocate CARD2 save data based on that
        fseek(saveFile, 0, SEEK_END);
        saveSize2 = ftell(saveFile);
        saveData = new uint8_t[saveSize2];
        fseek(saveFile, 0, SEEK_SET);
        fread(saveData, sizeof(uint8_t), saveSize2, saveFile);
        fclose(saveFile);
    }
    else {
        // Create a new CARD2 save and assume 1MB size
        saveData = new uint8_t[saveSize2 = 0x100000];
        memset(saveData, 0xFF, saveSize2);
    }
}

Cartridge::~Cartridge() {
    // Clean up the cartridge file and save data
    updateSave();
    if (cartFile) fclose(cartFile);
    if (saveData) delete[] saveData;
}

void Cartridge::reset() {
    // Reset relevant state for a system reboot
    memset(ntrCmd, 0, sizeof(ntrCmd));
    memset(ctrCmd, 0, sizeof(ctrCmd));
    ctrFifo = {};
    ntrReply = ctrReply = REPLY_NONE;
    ntrCount = ctrReadCount = ctrWriteCount = spiCount = spiTotal = 0;
    ctrAddress = spiAddress = spiCommand = spiStatus = 0;
    ntrMode = NTR_RAW;
    ntrAddress = 0;
    ntrMcnt = ntrRomcnt = ctrCnt = ctrBlkcnt = ctrSeccnt = 0;
    spiFifoCnt = spiFifoSelect = spiFifoBlklen = 0;
    spiFifoIntMask = spiFifoIntStat = 0;
    cfg9CardPower &= 0x1;
    ctrMode = false;
}

uint32_t Cartridge::readCart(uint32_t address) {
    // Handle overflow and CARD2 save reads, and leave the space before a bare ntrboot FIRM empty
    if (address >= cartSize || address < ntrFirmBase) return 0xFFFFFFFF;
    address -= ntrFirmBase;
    if (address >= saveBase && address < saveBase + saveSize2)
        return *(uint32_t*)&saveData[address - saveBase];

    // Read a value from cartridge ROM, loading new blocks from file as necessary
    if (((address ^ cartBase) >> 11) != 0) {
        cartBase = (address & ~0x7FF);
        fseek(cartFile, cartBase, SEEK_SET);
        fread(cartBlock, sizeof(uint32_t), 0x200, cartFile);
    }
    return cartBlock[(address >> 2) & 0x1FF];
}

uint32_t Cartridge::key1F(uint32_t z) {
    // Run the Blowfish round function on a value using the KEY1 S-boxes
    uint32_t a = key1Buf[0x12 + (z >> 24)];
    uint32_t b = key1Buf[0x112 + ((z >> 16) & 0xFF)];
    uint32_t c = key1Buf[0x212 + ((z >> 8) & 0xFF)];
    uint32_t d = key1Buf[0x312 + (z & 0xFF)];
    return ((a + b) ^ c) + d;
}

void Cartridge::key1Decrypt(uint32_t *data) {
    // Decrypt a 64-bit value with KEY1 Blowfish, in the order the cartridge receives it
    uint32_t y = data[0], x = data[1];
    for (int i = 0x11; i >= 0x2; i--) {
        uint32_t z = key1Buf[i] ^ x;
        x = key1F(z) ^ y;
        y = z;
    }
    data[0] = x ^ key1Buf[1];
    data[1] = y ^ key1Buf[0];
}

void Cartridge::initKey1() {
    // Build the retail ntrboot KEY1 table like the ARM9 boot ROM does, from the 4KB of
    // Blowfish data in the ARM11 boot ROM: the S-boxes are copied directly, and each
    // P-array byte is looked up in that data using the data's own first 0x48 bytes
    const uint8_t *data = core.memory.getBoot11() + 0xB498;
    uint8_t *buf = (uint8_t*)key1Buf;
    for (int i = 0; i < 0x48; i++)
        buf[i] = data[data[i] + ((i & 0xF) << 8)];
    memcpy(&buf[0x48], data, 0x1000);
}

void Cartridge::updateSave() {
    // Update the save file if its data changed
    if (!saveDirty) return;
    if (FILE *saveFile = fopen(savePath.c_str(), "wb")) {
        LOG_INFO("Writing updated save file to disk\n");
        fwrite(saveData, sizeof(uint8_t), std::max(saveSize1, saveSize2), saveFile);
        fclose(saveFile);
        saveDirty = false;
    }
}

void Cartridge::ntrWordReady() {
    // Indicate that a NTRCARD word is ready and trigger DRQs
    ntrRomcnt |= BIT(23);
    core.ndma.setDrq(0xC);
}

void Cartridge::ctrWordReady() {
    // Schedule the next word if not full and still running
    if ((ctrReadCount -= 4) > 0 && ctrFifo.size() < 7 && (ctrCnt & BIT(31)))
        core.schedule(CTR_WORD_READY, ctrClocks[(ctrCnt >> 24) & 0x7]);

    // Set the ready bit and trigger DRQs every 8 words
    if ((ctrReadCount & 0x1F) == 0) {
        ctrCnt |= BIT(27);
        core.ndma.setDrq(0x4);
    }

    // Push a value to the FIFO based on the current CTRCARD reply state
    switch (ctrReply) {
    case REPLY_CHIP1:
        // Reply with the primary 3DS cartridge chip ID
        return ctrFifo.push(cartId1);

    case REPLY_CHIP2:
        // Reply with the secondary 3DS cartridge chip ID
        return ctrFifo.push(cartId2);

    case REPLY_HEADER:
        // Reply with data from the initial cartridge header
        return ctrFifo.push(readCart(0x1000 + (((ctrAddress += 4) - 4) & 0x1FF)));

    case REPLY_ROM:
        // Reply with data from any address in the cartridge
        return ctrFifo.push(readCart((ctrAddress += 4) - 4));

    case REPLY_PROM:
        // Reply with a 16-byte unique ID (stubbed to zero), followed by 0x30 high bytes
        return ctrFifo.push((((ctrAddress += 4) & 0x3F) > 0x10) ? 0xFFFFFFFF : 0);

    case REPLY_CARD2:
        // Reply with a bit indicating if a CARD2 write is in progress
        return ctrFifo.push(ctrWriteCount > 0);

    default:
        // Reply with all high bits when there's no data
        return ctrFifo.push(0xFFFFFFFF);
    }
}

uint8_t Cartridge::spiTransfer(uint8_t value) {
    // End an SPICARD transfer and trigger an interrupt when its length is reached
    if (--spiCount == 0) {
        spiFifoCnt &= ~BIT(15);
        if (spiFifoIntMask & BIT(0)) {
            spiFifoIntStat |= BIT(0);
            core.interrupts.sendInterrupt(ARM9, 23);
        }
    }

    // Set the command byte on the first write
    if (++spiTotal == 1) {
        spiCommand = value;
        spiAddress = 0;
    }

    // Handle SPICARD accesses based on the command byte
    switch (spiCommand) {
    case 0x02: // Write byte data
        // Set the 3-byte address to write to and handle dummy bytes
        if (spiTotal <= 4) {
            if (spiTotal >= 2)
                spiAddress |= value << ((4 - spiTotal) * 8);
            return 0;
        }

        // Write save data and increment the address if enabled
        if ((spiStatus & BIT(1)) && spiAddress < saveSize1)
            saveData[spiAddress++] = value, saveDirty = true;
        return 0;

    case 0x03: // Read byte data
    case 0xEB: // Read quad data
        // Set the 3-byte address to read from and handle dummy bytes
        if (spiTotal <= (spiCommand == 0xEB ? 7 : 4)) {
            if (spiTotal >= 2 && spiTotal <= 4)
                spiAddress |= value << ((4 - spiTotal) * 8);
            return 0;
        }

        // Read save data and increment the address once it's set
        return (spiAddress < saveSize1) ? saveData[spiAddress++] : 0xFF;

    case 0x04: // Disable writes
        // Clear the write enable bit in the status register
        spiStatus &= ~BIT(1);
        return 0;

    case 0x05: // Read status
        // Read the FLASH status register
        return spiStatus;

    case 0x06: // Enable writes
        // Set the write enable bit in the status register
        spiStatus |= BIT(1);
        return 0;

    case 0x20: // Erase 4KB
        // Set the 3-byte address to erase
        if (spiTotal <= 4 && spiTotal >= 2)
            spiAddress |= value << ((4 - spiTotal) * 8);

        // On the last write, erase a 4KB block if enabled
        if (spiTotal != 4 || !(spiStatus & BIT(1))) return 0;
        for (int i = 0; i < 0x1000; i++)
            if (spiAddress + i < saveSize1)
                saveData[spiAddress + i] = 0xFF, saveDirty = true;
        return 0;

    case 0x9F: // Read ID
        // Read the 3DS cartridge save ID
        if (spiTotal <= 4 && spiTotal >= 2)
            return saveId >> ((spiTotal - 2) * 8);
        return 0;

    default:
        // Catch SPICARD accesses with unknown commands
        LOG_CRIT("Accessing SPICARD with unknown command: 0x%X\n", spiCommand);
        return 0;
    }
}

uint32_t Cartridge::readNtrData() {
    // Wait until a word is ready and then clear the ready bit
    if (~ntrRomcnt & BIT(23)) return 0xFFFFFFFF;
    ntrRomcnt &= ~BIT(23);
    core.ndma.clearDrq(0xC);

    // Decrement the read counter and check if finished
    if ((ntrCount -= 4) == 0) {
        // End the transfer and trigger interrupts if enabled
        ntrRomcnt &= ~BIT(31); // Not busy
        if (ntrMcnt & BIT(14)) {
            core.interrupts.sendInterrupt(ARM9, 27);
            core.interrupts.sendInterrupt(ARM11, 0x44);
        }
    }
    else {
        // Schedule the next word at either 4.2MHz or 6.7MHz
        core.schedule(NTR_WORD_READY, (ntrRomcnt & BIT(27)) ? 256 : 160);
    }

    // Return a value based on the current NTRCARD reply state
    switch (ntrReply) {
    case REPLY_CHIP1:
        // Reply with the primary 3DS cartridge chip ID
        return cartId1;

    case REPLY_CHIP2:
        // Reply with the secondary 3DS cartridge chip ID
        return cartId2;

    case REPLY_HEADER:
        // Reply with data from the first 4KB of an NTR image, repeating
        return readCart(((ntrAddress += 4) - 4) & 0xFFF);

    case REPLY_ROM:
        // Reply with data from any address in an NTR image
        return readCart((ntrAddress += 4) - 4);

    default:
        // Reply with all high bits when there's no data
        return 0xFFFFFFFF;
    }
}

uint32_t Cartridge::readCtrFifo() {
    // Schedule the next word if full but running, or end with an interrupt if done
    if (ctrFifo.size() == 8 && ctrReadCount > 0 && (ctrCnt & BIT(31))) {
        core.schedule(CTR_WORD_READY, ctrClocks[(ctrCnt >> 24) & 0x7]);
    }
    else if (ctrFifo.size() == 1 && ctrReadCount == 0) {
        ctrCnt &= ~BIT(31); // Not busy
        if (ctrCnt & BIT(30))
            core.interrupts.sendInterrupt(ARM9, 23);
    }

    // Pop a word from the CTRCARD FIFO and clear the ready bit if empty
    if (ctrFifo.empty()) return 0xFFFFFFFF;
    uint32_t value = ctrFifo.front();
    ctrFifo.pop();
    if (!ctrFifo.empty()) return value;
    ctrCnt &= ~BIT(27);
    core.ndma.clearDrq(0x4);
    return value;
}

uint32_t Cartridge::readSpiFifoData() {
    // Read up to 4 bytes from SPICARD if transferring in the read direction
    uint32_t value = 0;
    if ((spiFifoCnt & 0xA000) == 0x8000 && spiFifoSelect)
        for (int i = 0; i < 32 && spiCount; i += 8)
            value |= (spiTransfer(0) << i);
    return value;
}

void Cartridge::writeCfg9CardPower(uint16_t mask, uint16_t value) {
    // Write to the CFG9_CARD_POWER state bits
    mask &= 0xC;
    cfg9CardPower = (cfg9CardPower & ~mask) | (value & mask);

    // Change to off state automatically if requested
    if ((cfg9CardPower & 0xC) == 0xC)
        cfg9CardPower &= ~0xC;
}

void Cartridge::writeNtrMcnt(uint16_t mask, uint16_t value) {
    // Write to the NTRCARD_MCNT register
    mask &= 0xE043;
    ntrMcnt = (ntrMcnt & ~mask) | (value & mask);
}

void Cartridge::writeNtrRomcnt(uint32_t mask, uint32_t value) {
    // Write to the NTRCARD_ROMCNT register and check if a transfer was just started
    mask &= 0xFF7F7FFF;
    bool transfer = (~ntrRomcnt & value & mask & BIT(31));
    ntrRomcnt = (ntrRomcnt & ~mask) | (value & mask);
    if (!transfer) return;

    // Determine the size of the block to transfer
    switch (uint8_t size = (ntrRomcnt >> 24) & 0x7) {
        case 0: ntrCount = 0; break;
        case 7: ntrCount = 4; break;
        default: ntrCount = 0x100 << size; break;
    }

    // Byteswap the command and reset reply state
    uint64_t cmd = BSWAP64((uint64_t(ntrCmd[1]) << 32) | ntrCmd[0]);
    ntrReply = REPLY_NONE;

    // Interpret the NTRCARD command for NTR images, which can be booted with ntrboot
    if (cartFile && ntrImage) {
        ntrCommand(cmd);
    }

    // Interpret the NTRCARD command for CTR cartridges before they switch modes
    else if (cartFile && !ctrMode) {
        switch (cmd >> 56) {
        case 0x90: // Chip ID 1
            // Switch to primary chip ID reply state
            ntrReply = REPLY_CHIP1;
            break;

        case 0xA0: // Chip ID 2
            // Switch to secondary chip ID reply state
            ntrReply = REPLY_CHIP2;
            break;

        case 0x3E: // CTRCARD mode
            // Switch to CTRCARD mode
            LOG_INFO("Cartridge switching to CTRCARD mode\n");
            ctrMode = true;
            break;

        case 0x9F: case 0x71: // Reset or signal
            // Do nothing for these commands
            break;

        default:
            // Catch unknown NTRCARD commands
            LOG_CRIT("Unknown NTRCARD command: 0x%lX\n", cmd);
            break;
        }
    }

    // End the transfer and trigger interrupts instantly if the size is zero
    if (ntrCount == 0) {
        ntrRomcnt &= ~0x80800000; // Busy, word ready
        if (~ntrMcnt & BIT(14)) return;
        core.interrupts.sendInterrupt(ARM9, 27);
        core.interrupts.sendInterrupt(ARM11, 0x44);
        return;
    }

    // Schedule the first word at either 4.2MHz or 6.7MHz per byte
    core.schedule(NTR_WORD_READY, (ntrRomcnt & BIT(27)) ? 256 : 160);
}

void Cartridge::ntrCommand(uint64_t cmd) {
    // Decrypt KEY1 commands, which are sent as two words in reverse order
    if (ntrMode == NTR_KEY1) {
        uint32_t data[2] = { uint32_t(cmd), uint32_t(cmd >> 32) };
        key1Decrypt(data);
        cmd = (uint64_t(data[1]) << 32) | data[0];
    }

    switch (ntrMode) {
    case NTR_RAW:
        switch (cmd >> 56) {
        case 0x9F: // Dummy
            return;

        case 0x00: // Header
            // Switch to header reply state and reset the address
            ntrReply = REPLY_HEADER;
            ntrAddress = 0;
            return;

        case 0x90: // Chip ID
            // Switch to chip ID reply state
            ntrReply = REPLY_CHIP1;
            return;

        case 0x3C: // Activate KEY1
            // Set up the KEY1 table and switch to KEY1 mode
            LOG_INFO("NTR cartridge switching to KEY1 mode\n");
            if (Settings::unitType != 0)
                LOG_WARN("Dev unit ntrboot uses a different KEY1 table, which isn't supported\n");
            initKey1();
            ntrMode = NTR_KEY1;
            return;
        }
        break;

    case NTR_KEY1:
        switch (cmd >> 60) {
        case 0x4: // Activate KEY2
            // Do nothing, since KEY2 is transparent when neither side emulates it
            return;

        case 0x1: // Chip ID
            // Switch to chip ID reply state
            ntrReply = REPLY_CHIP1;
            return;

        case 0x2: // Secure area block
            // Read a 4KB secure area block, with the block number in bits 44-59
            ntrReply = REPLY_ROM;
            ntrAddress = ((cmd >> 44) & 0xFFFF) << 12;
            return;

        case 0xA: // Enter main data mode
            // Switch to KEY2 mode
            LOG_INFO("NTR cartridge switching to KEY2 mode\n");
            ntrMode = NTR_KEY2;
            return;
        }
        break;

    case NTR_KEY2:
        switch (cmd >> 56) {
        case 0xB7: // Data read
            // Switch to ROM reply state and set the 32-bit address
            ntrReply = REPLY_ROM;
            ntrAddress = cmd >> 24;
            LOG_INFO("Starting NTRCARD read from address 0x%X with size 0x%X\n", ntrAddress, ntrCount);
            return;

        case 0xB8: // Chip ID
            // Switch to chip ID reply state
            ntrReply = REPLY_CHIP1;
            return;
        }
        break;
    }

    // Catch unknown NTRCARD commands
    LOG_CRIT("Unknown NTRCARD command in mode %d: 0x%llX\n", ntrMode, (unsigned long long)cmd);
}

void Cartridge::writeNtrCmd(int i, uint32_t mask, uint32_t value) {
    // Write to a 32-bit part of the NTRCARD_CMD register
    ntrCmd[i] = (ntrCmd[i] & ~mask) | (value & mask);
}

void Cartridge::writeCtrCnt(uint32_t mask, uint32_t value) {
    // Write to the CTRCARD_CNT register and check if a transfer was just started
    mask &= 0xF70F825F;
    bool transfer = (~ctrCnt & value & mask & BIT(31));
    ctrCnt = (ctrCnt & ~mask) | (value & mask);
    if (!transfer) return;

    // Determine the total size of data to transfer
    static const uint16_t sizes[9] = { 0x0, 0x4, 0x10, 0x40, 0x200, 0x400, 0x800, 0x1000, 0x2000 };
    uint16_t blkSize = sizes[std::min(8U, (ctrCnt >> 16) & 0xF)];
    ctrReadCount = blkSize * ((ctrBlkcnt & 0x7FFF) + 1);

    // Get the command in two parts and reset reply state
    uint64_t cmdL = (uint64_t(ctrCmd[1]) << 32) | ctrCmd[0];
    uint64_t cmdH = (uint64_t(ctrCmd[3]) << 32) | ctrCmd[2];
    ctrReply = REPLY_NONE;
    ctrFifo = {};

    // Interpret the CTRCARD command
    if (cartFile && ctrMode) {
        switch (cmdH >> 56) {
        case 0xA2: // Chip ID 1
            // Switch to primary chip ID reply state
            ctrReply = REPLY_CHIP1;
            break;

        case 0xA3: // Chip ID 2
            // Switch to secondary chip ID reply state
            ctrReply = REPLY_CHIP2;
            break;

        case 0x82: // Header
            // Switch to header reply state and reset the address
            ctrReply = REPLY_HEADER;
            ctrAddress = 0;
            break;

        case 0xBF: // Cart read
            // Switch to cart read reply state and set the address
            ctrReply = REPLY_ROM;
            ctrAddress = cmdH;
            LOG_INFO("Starting CTRCARD read from address 0x%X with size 0x%X\n", ctrAddress, ctrReadCount);
            ctrCnt &= ~BIT(27); // Not ready
            break;

        case 0xC3: // Cart write
            // Set parameters for a cart write and trigger DRQs right away
            ctrAddress = cmdH;
            ctrWriteCount = blkSize * uint32_t(cmdL);
            LOG_INFO("Starting CTRCARD write to address 0x%X with size 0x%X\n", ctrAddress, ctrWriteCount);
            ctrCnt |= BIT(27); // Ready
            core.ndma.setDrq(0x4);

            // Override the typical read response
            ctrCnt &= ~BIT(31); // Not busy
            ctrReadCount = 0;
            return;

        case 0xC6: // Unique ID
            // Switch to PROM reply state and reset the address
            ctrReply = REPLY_PROM;
            ctrAddress = 0;
            break;

        case 0xC7: // Write status
            // Switch to CARD2 write status reply state
            ctrReply = REPLY_CARD2;
            break;

        case 0x83: case 0xC5: // Reseed or refresh
            // Do nothing for these commands
            break;

        default:
            // Catch unknown CTRCARD commands
            LOG_CRIT("Unknown CTRCARD command: 0x%lX%016lX\n", cmdH, cmdL);
            break;
        }
    }

    // End the transfer and trigger an interrupt instantly if the size is zero
    if (ctrReadCount == 0) {
        ctrCnt &= ~BIT(31); // Not busy
        if (ctrCnt & BIT(30))
            core.interrupts.sendInterrupt(ARM9, 23);
        return;
    }

    // Schedule the first word between 4.2MHz to 16.7MHz per byte
    if (ctrFifo.size() < 8)
        core.schedule(CTR_WORD_READY, ctrClocks[(ctrCnt >> 24) & 0x7]);
}

void Cartridge::writeCtrBlkcnt(uint32_t mask, uint32_t value) {
    // Write to the CTRCARD_BLKCNT register
    mask &= 0x1FFF7FFF;
    ctrBlkcnt = (ctrBlkcnt & ~mask) | (value & mask);
}

void Cartridge::writeCtrSeccnt(uint32_t mask, uint32_t value) {
    // Write to the CTRCARD_SECCNT register
    mask &= 0x307;
    ctrSeccnt = (ctrSeccnt & ~mask) | (value & mask);

    // Set the ready bit if crypto is enabled, but don't actually do anything
    ctrSeccnt = (ctrSeccnt & ~BIT(14)) | ((ctrSeccnt & BIT(2)) << 12);
}

void Cartridge::writeCtrCmd(int i, uint32_t mask, uint32_t value) {
    // Write to a 32-bit part of the CTRCARD_CMD register
    ctrCmd[i] = (ctrCmd[i] & ~mask) | (value & mask);
}

void Cartridge::writeCtrFifo(uint32_t mask, uint32_t value) {
    // Write a word to the cart if writable and increment the address
    if (!ctrWriteCount) return;
    if (ctrAddress >= saveBase && ctrAddress < saveBase + saveSize2)
        *(uint32_t*)&saveData[ctrAddress - saveBase] = (value & mask), saveDirty = true;
    ctrAddress += 4;

    // Decrement the write count and update state
    ctrCnt &= ~BIT(31); // Not busy
    if ((ctrWriteCount -= 4) == 0) {
        // Trigger an interrupt once the last word is written
        if (ctrCnt & BIT(30))
            core.interrupts.sendInterrupt(ARM9, 23);
    }
    else if ((ctrWriteCount & 0x1F) == 0) {
        // Set the ready bit and trigger DRQs every 8 words
        ctrCnt |= BIT(27);
        core.ndma.setDrq(0x4);
    }
}

void Cartridge::writeSpiFifoCnt(uint32_t mask, uint32_t value) {
    // Write to the SPICARD_FIFO_CNT register
    mask &= 0xB007;
    uint32_t old = spiFifoCnt;
    spiFifoCnt = (spiFifoCnt & ~mask) | (value & mask);

    // Reload SPICARD transfer length and chip select if the start bit was newly set
    if (!(~old & spiFifoCnt & BIT(15))) return;
    spiCount = spiFifoBlklen;
    spiFifoSelect |= BIT(0);
}

void Cartridge::writeSpiFifoSelect(uint32_t mask, uint32_t value) {
    // Write to the SPICARD_FIFO_SELECT register
    mask &= 0x1;
    spiFifoSelect = (spiFifoSelect & ~mask) | (value & mask);

    // Reset SPICARD transfer state when the chip is deselected
    if (!spiFifoSelect)
        spiTotal = 0;
}

void Cartridge::writeSpiFifoBlklen(uint32_t mask, uint32_t value) {
    // Write to the SPICARD_FIFO_BLKLEN register
    mask &= 0x1FFFFF;
    spiFifoBlklen = (spiFifoBlklen & ~mask) | (value & mask);
}

void Cartridge::writeSpiFifoData(uint32_t mask, uint32_t value) {
    // Write up to 4 bytes to SPICARD if transferring in the write direction
    if ((spiFifoCnt & 0xA000) == 0xA000 && spiFifoSelect)
        for (int i = 0; i < 32 && spiCount; i += 8)
            spiTransfer((value & mask) >> i);
}

void Cartridge::writeSpiFifoIntMask(uint32_t mask, uint32_t value) {
    // Write to the SPICARD_FIFO_INT_MASK register
    mask &= 0xF;
    spiFifoIntMask = (spiFifoIntMask & ~mask) | (value & mask);
}

void Cartridge::writeSpiFifoIntStat(uint32_t mask, uint32_t value) {
    // Acknowledge bits in the SPICARD_FIFO_INT_STAT register
    spiFifoIntStat &= ~(value & mask);
}
