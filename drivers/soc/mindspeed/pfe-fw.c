// SPDX-License-Identifier: GPL-2.0-only

#include <linux/device.h>
#include <linux/elf.h>
#include <linux/firmware.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/unaligned.h>

#include "pfe.h"

#define FW_DIR			"mindspeed/ds414j/barebox-20140911/"
#define PFE_ELF_MACHINE		0x006f
#define PFE_ELF_FLAGS		0x00040005
#define PFE_ELF_MAX_SECTIONS	32
#define PE_PMEM_VADDR		0x10000
#define PE_SEL_SHIFT		20
#define PE_MEM_WRITE		BIT(31)
#define PE_MEM_DMEM		BIT(16)
#define PE_MEM_PMEM		BIT(15)
#define PE_MEM_LANES_SHIFT	24

enum pfe_section_target {
	PE_DMEM,
	PE_PMEM,
	UTIL_DDR_TEXT,
	UTIL_DDR_DATA,
};

struct pfe_fw_target {
	const char *name;
	const char *filename;
	unsigned int command;
	unsigned int wdata;
	unsigned int rdata;
	unsigned int cores;
	u32 dmem_size;
	u32 pmem_size;
	u32 entry;
	u32 vector;
	u32 status;
	bool has_drop;
};

static const struct pfe_fw_target targets[] = {
	{ "CLASS", FW_DIR "class.elf", 0x320100, 0x320104, 0x320108,
	  PFE_CLASS_COUNT, SZ_8K, SZ_32K, PE_PMEM_VADDR, 0x1f80, 0x800, true },
	{ "TMU", FW_DIR "tmu.elf", 0x3100e4, 0x3100e8, 0x3100ec,
	  PFE_TMU_COUNT, SZ_2K, SZ_8K, PE_PMEM_VADDR, 0, 0x80, false },
	{ "UTIL", FW_DIR "util.elf", 0x360100, 0x360104, 0x360108,
	  PFE_UTIL_COUNT, SZ_8K, 0, PFE_UTIL_FW_DDR, 0x1f80, 0, false },
};

struct pfe_fw_section {
	const char *name;
	const u8 *data;
	u32 addr;
	u32 size;
	enum pfe_section_target target;
};

struct pfe_fw_image {
	const struct firmware *fw;
	struct pfe_fw_section section[PFE_ELF_MAX_SECTIONS];
	unsigned int count;
};

static bool pfe_span(u32 start, u32 len, size_t limit)
{
	return start <= limit && len <= limit - start;
}

static int pfe_fw_section_target(const struct pfe_fw_target *pe,
				 struct pfe_fw_section *section, bool executable)
{
	u32 addr = section->addr;
	u32 len = section->size;

	if (!executable && pfe_span(addr, len, pe->dmem_size)) {
		section->target = PE_DMEM;
		return IS_ALIGNED(addr, 4) ? 0 : -EINVAL;
	}

	if (executable && pe->pmem_size && addr >= PE_PMEM_VADDR &&
	    pfe_span(addr - PE_PMEM_VADDR, len, pe->pmem_size)) {
		section->target = PE_PMEM;
		return IS_ALIGNED(addr, 4) && IS_ALIGNED(len, 2) ? 0 : -EINVAL;
	}

	if (pe->entry == PFE_UTIL_FW_DDR && addr >= PFE_UTIL_FW_DDR &&
	    pfe_span(addr - PFE_UTIL_FW_DDR, len, PFE_UTIL_FW_BYTES)) {
		section->target = executable ? UTIL_DDR_TEXT : UTIL_DDR_DATA;
		if (executable)
			return IS_ALIGNED(addr | len, 2) ? 0 : -EINVAL;

		/* Data must not share a swapped instruction fetch word. */
		return IS_ALIGNED(addr, 8) ? 0 : -EINVAL;
	}

	return -ERANGE;
}

static int pfe_fw_parse(const struct pfe_fw_target *pe, struct pfe_fw_image *image)
{
	const struct firmware *fw = image->fw;
	const Elf32_Ehdr *hdr;
	const Elf32_Shdr *sections, *names;
	const char *strings;
	struct pfe_fw_section *section, *previous;
	u32 shoff, str_off, str_size, addr, len, offset, align, name, type, flags;
	bool has_entry = false, has_vector = false, has_status = false;
	bool has_shared = pe->entry != PFE_UTIL_FW_DDR;
	unsigned int shnum, str_index, i, j;
	int ret;

	if (fw->size < sizeof(*hdr) || fw->size > SZ_64K)
		return -EINVAL;

	hdr = (const Elf32_Ehdr *)fw->data;
	if (memcmp(hdr->e_ident, ELFMAG, SELFMAG) ||
	    hdr->e_ident[EI_CLASS] != ELFCLASS32 ||
	    hdr->e_ident[EI_DATA] != ELFDATA2MSB ||
	    hdr->e_ident[EI_VERSION] != EV_CURRENT ||
	    get_unaligned_be16(&hdr->e_type) != ET_EXEC ||
	    get_unaligned_be16(&hdr->e_machine) != PFE_ELF_MACHINE ||
	    get_unaligned_be32(&hdr->e_version) != EV_CURRENT ||
	    get_unaligned_be32(&hdr->e_flags) != PFE_ELF_FLAGS ||
	    get_unaligned_be32(&hdr->e_entry) != pe->entry ||
	    get_unaligned_be16(&hdr->e_ehsize) != sizeof(*hdr) ||
	    get_unaligned_be16(&hdr->e_shentsize) != sizeof(*sections))
		return -ENOEXEC;

	shoff = get_unaligned_be32(&hdr->e_shoff);
	shnum = get_unaligned_be16(&hdr->e_shnum);
	str_index = get_unaligned_be16(&hdr->e_shstrndx);
	if (!shnum || shnum > PFE_ELF_MAX_SECTIONS || !str_index ||
	    str_index >= shnum || shoff < sizeof(*hdr) ||
	    !IS_ALIGNED(shoff, 4) || !pfe_span(shoff, shnum * sizeof(*sections), fw->size))
		return -EINVAL;

	sections = (const Elf32_Shdr *)(fw->data + shoff);
	names = &sections[str_index];
	str_off = get_unaligned_be32(&names->sh_offset);
	str_size = get_unaligned_be32(&names->sh_size);
	if (get_unaligned_be32(&names->sh_type) != SHT_STRTAB ||
	    !str_size || !pfe_span(str_off, str_size, fw->size))
		return -EINVAL;
	strings = (const char *)(fw->data + str_off);

	for (i = 1; i < shnum; i++) {
		flags = get_unaligned_be32(&sections[i].sh_flags);
		len = get_unaligned_be32(&sections[i].sh_size);
		if (!(flags & SHF_ALLOC) || !len)
			continue;
		if (flags & ~(SHF_ALLOC | SHF_WRITE | SHF_EXECINSTR | SHF_MERGE))
			return -EINVAL;

		addr = get_unaligned_be32(&sections[i].sh_addr);
		type = get_unaligned_be32(&sections[i].sh_type);
		offset = get_unaligned_be32(&sections[i].sh_offset);
		align = get_unaligned_be32(&sections[i].sh_addralign);
		name = get_unaligned_be32(&sections[i].sh_name);
		if (name >= str_size || !memchr(strings + name, 0, str_size - name) ||
		    (align && (!is_power_of_2(align) || !IS_ALIGNED(addr, align))) ||
		    (type != SHT_PROGBITS && type != SHT_NOBITS) ||
		    (type == SHT_PROGBITS &&
		     (!pfe_span(offset, len, fw->size) || (align && !IS_ALIGNED(offset, align)))) ||
		    (type == SHT_NOBITS && (flags & SHF_EXECINSTR)))
			return -EINVAL;

		section = &image->section[image->count];
		section->name = strings + name;
		section->addr = addr;
		section->size = len;
		section->data = type == SHT_PROGBITS ? fw->data + offset : NULL;
		ret = pfe_fw_section_target(pe, section, flags & SHF_EXECINSTR);
		if (ret)
			return ret;

		for (j = 0; j < image->count; j++) {
			previous = &image->section[j];
			if (addr < previous->addr + previous->size &&
			    previous->addr < addr + len)
				return -EINVAL;
			if ((section->target == UTIL_DDR_TEXT && previous->target == UTIL_DDR_DATA) ||
			    (section->target == UTIL_DDR_DATA && previous->target == UTIL_DDR_TEXT)) {
				if (round_down(addr, 8) < ALIGN(previous->addr + previous->size, 8) &&
				    round_down(previous->addr, 8) < ALIGN(addr + len, 8))
					return -EINVAL;
			}
		}
		image->count++;
		if ((flags & SHF_EXECINSTR) && addr <= pe->entry && pe->entry - addr < len)
			has_entry = true;
		if (section->target != PE_DMEM || !section->data)
			continue;
		if (addr == pe->vector && len == 0x28 && !strcmp(section->name, ".vector"))
			has_vector = true;
		if (addr == pe->status && len == 0x20 && !strcmp(section->name, ".dmem_pestatus"))
			has_status = true;
		if (addr == 0xae0 && len == 0x520 && !strcmp(section->name, ".dmem_sh"))
			has_shared = true;
	}

	return has_entry && has_vector && has_status && has_shared ? 0 : -ENOEXEC;
}

static int pfe_fw_pe_section(struct comcerto_pfe *pfe, const struct pfe_fw_target *pe,
			     const struct pfe_fw_section *section, unsigned int core,
			     bool verify)
{
	u32 addr = section->addr, command, data, value, mask;
	unsigned int start, pos, len, i;

	start = section->target == PE_PMEM ? addr - PE_PMEM_VADDR : addr;
	for (pos = 0; pos < section->size; pos += len) {
		len = min_t(u32, 4, section->size - pos);
		command = (core << PE_SEL_SHIFT) | (start + pos);
		command |= section->target == PE_PMEM ? PE_MEM_PMEM : PE_MEM_DMEM;
		command |= (GENMASK(3, 0) & (0xf << (4 - len))) << PE_MEM_LANES_SHIFT;
		data = 0;
		if (section->data)
			for (i = 0; i < len; i++)
				data |= (u32)section->data[pos + i] << (24 - 8 * i);

		if (!verify) {
			writel(data, pfe->cbus + pe->wdata);
			writel(command | PE_MEM_WRITE, pfe->cbus + pe->command);
			continue;
		}

		mask = U32_MAX << ((4 - len) * 8);
		writel(command, pfe->cbus + pe->command);
		value = readl(pfe->cbus + pe->rdata) & mask;
		if (value != data)
			return dev_err_probe(pfe->dev, -EIO,
				"%s%u %s at %#x: read %#x expected %#x\n",
				pe->name, core, section->name, addr + pos, value, data);
	}

	return 0;
}

static int pfe_fw_util_ddr(struct comcerto_pfe *pfe, void __iomem *ddr,
			   const struct pfe_fw_section *section, bool verify)
{
	unsigned int addr, pos, len, lane;
	void __iomem *offset;
	u32 data, value;

	addr = section->addr - PFE_UTIL_FW_DDR;
	if (section->target == UTIL_DDR_DATA && !verify) {
		if (section->data)
			memcpy_toio(ddr + addr, section->data, section->size);
		else
			memset_io(ddr + addr, 0, section->size);
		return 0;
	}

	for (pos = 0; pos < section->size; pos += len) {
		if (section->target == UTIL_DDR_TEXT) {
			/* UTIL fetch presents each aligned 64-bit word byte reversed. */
			lane = (addr + pos) & 7;
			len = !(lane & 3) && section->size - pos >= 4 ? 4 : 2;
			offset = ddr + round_down(addr + pos, 8) + 8 - lane - len;
			data = len == 4 ? get_unaligned_be32(section->data + pos) :
					 get_unaligned_be16(section->data + pos);
			if (!verify) {
				if (len == 4)
					writel(data, offset);
				else
					writew(data, offset);
				continue;
			}
			value = len == 4 ? readl(offset) : readw(offset);
		} else {
			len = 1;
			value = readb(ddr + addr + pos);
			data = section->data ? section->data[pos] : 0;
		}
		if (value != data)
			return dev_err_probe(pfe->dev, -EIO,
				"UTIL %s at %#x: read %#x expected %#x\n",
				section->name, section->addr + pos, value, data);
	}

	return 0;
}

static int pfe_fw_transfer(struct comcerto_pfe *pfe, const struct pfe_fw_target *pe,
			   const struct pfe_fw_image *image, void __iomem *util_ddr,
			   bool verify)
{
	const struct pfe_fw_section *section;
	unsigned int i, core;
	int ret;

	for (i = 0; i < image->count; i++) {
		section = &image->section[i];
		if (section->target == UTIL_DDR_DATA || section->target == UTIL_DDR_TEXT) {
			ret = pfe_fw_util_ddr(pfe, util_ddr, section, verify);
			if (ret)
				return ret;
			continue;
		}

		for (core = 0; core < pe->cores; core++) {
			ret = pfe_fw_pe_section(pfe, pe, section, core, verify);
			if (ret)
				return ret;
		}
	}

	return 0;
}

int comcerto_pfe_load_firmware(struct comcerto_pfe *pfe)
{
	struct pfe_fw_image *images;
	void __iomem *util_ddr;
	unsigned int i;
	int ret;

	images = kcalloc(ARRAY_SIZE(targets), sizeof(*images), GFP_KERNEL);
	if (!images)
		return -ENOMEM;

	for (i = 0; i < ARRAY_SIZE(targets); i++) {
		ret = request_firmware(&images[i].fw, targets[i].filename, pfe->dev);
		if (ret) {
			dev_err(pfe->dev, "firmware request failed: %s (%d)\n",
				targets[i].filename, ret);
			goto out;
		}
		ret = pfe_fw_parse(&targets[i], &images[i]);
		if (ret) {
			dev_err(pfe->dev, "invalid PE ELF: %s (%d)\n", targets[i].filename, ret);
			goto out;
		}
	}

	util_ddr = ioremap_wc(PFE_UTIL_FW_DDR, PFE_UTIL_FW_BYTES);
	if (!util_ddr) {
		ret = -ENOMEM;
		goto out;
	}

	for (i = 0; i < ARRAY_SIZE(targets); i++) {
		dev_info(pfe->dev, "B4.3 loading %s (%u sections, %u PE)\n",
			 targets[i].name, images[i].count, targets[i].cores);
		ret = pfe_fw_transfer(pfe, &targets[i], &images[i], util_ddr, false);
		if (ret)
			goto unmap;
	}
	/* Finish DDR writes before verifying the UTIL fetch image. */
	wmb();

	for (i = 0; i < ARRAY_SIZE(targets); i++) {
		ret = pfe_fw_transfer(pfe, &targets[i], &images[i], util_ddr, true);
		if (ret)
			goto unmap;
		dev_info(pfe->dev, "B4.3 %s firmware readback verified\n", targets[i].name);
	}

unmap:
	iounmap(util_ddr);
out:
	for (i = 0; i < ARRAY_SIZE(targets); i++)
		release_firmware(images[i].fw);
	kfree(images);
	return ret;
}

MODULE_FIRMWARE(FW_DIR "class.elf");
MODULE_FIRMWARE(FW_DIR "tmu.elf");
MODULE_FIRMWARE(FW_DIR "util.elf");

static u32 pfe_fw_read_dmem_word(struct comcerto_pfe *pfe,
				const struct pfe_fw_target *target,
				unsigned int core, u32 addr)
{
	u32 command = (core << PE_SEL_SHIFT) | PE_MEM_DMEM |
		      (0xf << PE_MEM_LANES_SHIFT) | addr;

	/* RDATA represents the four DMEM bytes with the first byte in bits 31:24. */
	writel(command, pfe->cbus + target->command);
	return readl(pfe->cbus + target->rdata);
}

void comcerto_pfe_fw_sample_status(struct comcerto_pfe *pfe,
				  struct pfe_pe_status *status, const char *phase,
				   bool state_only)
{
	const struct pfe_fw_target *target;
	unsigned int i, core;

	for (i = 0; i < ARRAY_SIZE(targets); i++) {
		target = &targets[i];
		for (core = 0; core < target->cores; core++, status++) {
			status->state = pfe_fw_read_dmem_word(pfe, target, core, target->status);
			if (state_only)
				continue;
			status->activity = pfe_fw_read_dmem_word(pfe, target, core,
								target->status + 4);
			status->rx = pfe_fw_read_dmem_word(pfe, target, core, target->status + 8);
			status->tx = pfe_fw_read_dmem_word(pfe, target, core, target->status + 12);
			if (target->has_drop)
				status->drop = pfe_fw_read_dmem_word(pfe, target, core,
								    target->status + 16);
			else
				status->drop = 0;
			dev_dbg(pfe->dev, "B4.5a %s %s%u state=%08x ctr=%08x rx=%08x tx=%08x drop=%08x\n",
				 phase, target->name, core, status->state, status->activity,
				 status->rx, status->tx, status->drop);
		}
	}
}
