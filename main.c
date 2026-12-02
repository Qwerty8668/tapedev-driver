#include <linux/mqueue.h>
#include <linux/module.h>
#include <linux/sched.h>
#include <linux/fs.h>
#include <linux/blk-mq.h>
#include <linux/dma-mapping.h>
#include <linux/pci.h>
#include <linux/err.h>

#include "tapedev.h"

#define TIMEOUT_MS 				5000
#define TAPEDEV_SECT_OFFSET 			0x100
#define TAPEDEV_SECT_MIN_BLOCKSIZE 		512
#define TAPEDEV_SECT_MAX_TAPE_SIZE 		(512 * 8192)
#define TAPEDEV_SECT_BASE_TAPE_MULTIPLIER 	32U
#define TAPEDEV_SECT_TAPE_CHUNK_SIZE 		8192U
#define DMA_ALIGNMENT				512
#define MAX_SEGMENTS				512
#define PT_ENTRIES				512
#define PT_SIZE					(PT_ENTRIES * sizeof(u64))
#define KERNEL_SECTOR_SIZE			512
#define MAX_CMD_BLOCKS 				0x7FFF

#define TAPEDEV_IOCTL_GET_INFO             	_IOR('~', 0, struct tapedev_sect_info)
#define TAPEDEV_IOCTL_EJECT_TAPE           	_IO('~', 1)

struct tapedev_sect_info {
    uint32_t tapes;
    uint32_t tape_type;
    uint32_t current_tape;
};

int tapedev_major;
DEFINE_IDA(tapedev_ida);

static const u32 tapedev_sect_done_bits[] = {
	BIT(TAPEDEV_IRQ_SECT_0_DONE),
	BIT(TAPEDEV_IRQ_SECT_1_DONE),
	BIT(TAPEDEV_IRQ_SECT_2_DONE),
	BIT(TAPEDEV_IRQ_SECT_3_DONE),
	BIT(TAPEDEV_IRQ_SECT_4_DONE),
	BIT(TAPEDEV_IRQ_SECT_5_DONE),
	BIT(TAPEDEV_IRQ_SECT_6_DONE),
	BIT(TAPEDEV_IRQ_SECT_7_DONE),
};

static const u32 tapedev_sect_error_bits[] = {
	BIT(TAPEDEV_IRQ_SECT_0_ERROR),
	BIT(TAPEDEV_IRQ_SECT_1_ERROR),
	BIT(TAPEDEV_IRQ_SECT_2_ERROR),
	BIT(TAPEDEV_IRQ_SECT_3_ERROR),
	BIT(TAPEDEV_IRQ_SECT_4_ERROR),
	BIT(TAPEDEV_IRQ_SECT_5_ERROR),
	BIT(TAPEDEV_IRQ_SECT_6_ERROR),
	BIT(TAPEDEV_IRQ_SECT_7_ERROR),
};

struct tapedev_section {
	struct tapedev_device	*parent;
	void __iomem 		*base_addr;
	int 			sect_id;
	u32 			num_tapes;
	u32 			tape_size;
	u32			tape_type;
	u32 			blocksize;
	u32 			current_tape;
	struct gendisk		*disk;
	struct blk_mq_tag_set 	tag_set;
	struct completion  sect_done;
	bool               sect_error;
	struct mutex            ioctl_mutex;
};

struct tapedev_device {
	struct device 		*dev;
	void __iomem 		*base_addr;
	int 			dev_id;
	struct completion 	init_done;
	struct gendisk		*disk;
	struct blk_mq_tag_set	tag_set;
	u32 			num_sections;
	struct tapedev_section 	sections_arr[8];
	u32 			blocksize;
};

struct tapedev_cmd {
	blk_status_t error;
	struct scatterlist sg[512];
	int nents;
	int dma_nents;
	struct completion  done;
	dma_addr_t         pt_dma;
	u64               *pt_cpu;
};

static const struct pci_device_id tapedev_ids[] = {
	{ PCI_DEVICE(PCI_VENDOR_ID_TAPEDEV, PCI_DEVICE_ID_TAPEDEV) },
	{ }
};

static inline void __iomem *tapedev_sect_base(void __iomem *priv_base, int sect_idx) 
{
	return priv_base + ((sect_idx + 1) * TAPEDEV_SECT_OFFSET);
}

static void tapedev_irq_clear(void __iomem * iomem, unsigned long mask) 
{
	iowrite32(mask, iomem + TAPEDEV_IRQ_CLEAR_ADDR);
}

static void tapedev_irq_clear_all(void __iomem *iomem) 
{
	tapedev_irq_clear(iomem, 0xFFFFFFFF);
}

static void tapedev_disable(void __iomem *iomem) 
{
	iowrite32(0, iomem + TAPEDEV_ENABLE_ADDR);
}

static void tapedev_enable(void __iomem *iomem) 
{
	iowrite32(1, iomem + TAPEDEV_ENABLE_ADDR);
}

static int tapedev_wait_init_done(struct tapedev_device *priv, const unsigned int ms) 
{
	unsigned long timeout;

	timeout = msecs_to_jiffies(ms); 
	if (!wait_for_completion_timeout(&priv->init_done, timeout)) {
		dev_err(priv->dev, "Timeout: Device initialization failed\n");
		return -ETIMEDOUT;
	}
	return 0;
}

static int tapedev_enable_wait(struct tapedev_device *priv, const unsigned int ms) 
{
	tapedev_enable(priv->base_addr);
	
	return tapedev_wait_init_done(priv, ms);
}


static void tapedev_set_irq_mask(void __iomem *base_addr, unsigned long mask) 
{
	iowrite32(mask, base_addr + TAPEDEV_IRQ_MASK_ADDR);
}

static u32 tapedev_irq_status(void __iomem *base_addr) 
{
	return ioread32(base_addr + TAPEDEV_IRQ_STATUS_ADDR);
}

static u32 tapedev_sections(void __iomem *base_addr) 
{
	return ioread32(base_addr + TAPEDEV_SECTIONS_ADDR);
}

static u32 tapedev_sect_tapes(void __iomem *base_addr) 
{
	return ioread32(base_addr + TAPEDEV_SECT_TAPES_ADDR);
}

static void tapedev_sect_buffer_ptr(void __iomem *base_addr, dma_addr_t pt_dma) 
{
	iowrite32((u32)(pt_dma >> 9), base_addr + TAPEDEV_SECT_BUFFER_PTR_ADDR);
}

static u32 tapedev_sect_tape_size(void __iomem *base_addr, u32 *tape_type) 
{
	u32 tape_size_reg;
	u32 tape_size;
	
	tape_size_reg = ioread32(base_addr + TAPEDEV_SECT_TAPE_SIZE_ADDR);

	if (tape_size_reg >= 5) {
		return 0;
	}

	*tape_type = tape_size_reg;

	tape_size = (TAPEDEV_SECT_BASE_TAPE_MULTIPLIER << tape_size_reg) * TAPEDEV_SECT_TAPE_CHUNK_SIZE;
	if (tape_size > TAPEDEV_SECT_MAX_TAPE_SIZE)
		return 0;

	return tape_size;
}

static u32 tapedev_sect_blocksize(void __iomem *base_addr) 
{
	u32 blocksize_reg;
	u32 blocksize;

	blocksize_reg = ioread32(base_addr + TAPEDEV_SECT_TAPE_BLOCKSIZE_ADDR);

	if (blocksize_reg >= 5) {
		return 0;
	}

	blocksize = (unsigned int)TAPEDEV_SECT_MIN_BLOCKSIZE << blocksize_reg;
	if (blocksize > TAPEDEV_SECT_MAX_BLOCKSIZE) 
		return 0;

	return blocksize;
}

static irqreturn_t tapedev_irq_handler(int irq, void *dev_id) 
{
	struct tapedev_device *priv = dev_id;
	u32 status, clear_mask = 0;

	status = tapedev_irq_status(priv->base_addr);

	if (status == 0) {
		return IRQ_NONE;
	}

	if (status & BIT(TAPEDEV_IRQ_INIT_DONE)) {
		clear_mask |= BIT(TAPEDEV_IRQ_INIT_DONE);
	}

	if (status & BIT(TAPEDEV_IRQ_HW_ERROR)) {
		clear_mask |= BIT(TAPEDEV_IRQ_HW_ERROR);
	}

	for (int n = 0; n < priv->num_sections; n++) {
		u32 done_bit = tapedev_sect_done_bits[n];
		u32 err_bit  = tapedev_sect_error_bits[n];

		if (status & (done_bit | err_bit)) {
			clear_mask |= (done_bit | err_bit);
		}
	}

	tapedev_irq_clear(priv->base_addr, clear_mask);

	if (status & BIT(TAPEDEV_IRQ_INIT_DONE)) {
		dev_info(priv->dev, "IRQ signal: init done\n");
		complete(&priv->init_done);
	}

	if (status & BIT(TAPEDEV_IRQ_HW_ERROR)) {
		dev_err(priv->dev, "IRQ signal: hardware error\n");
	}

	for (int n = 0; n < priv->num_sections; n++) {
		u32 done_bit = tapedev_sect_done_bits[n];
		u32 err_bit  = tapedev_sect_error_bits[n];

		if (status & (done_bit | err_bit)) {
			struct tapedev_section *s = &priv->sections_arr[n];
			
			if (status & err_bit) {
				s->sect_error = true;
			}
			complete(&s->sect_done);
		}
	}

	return IRQ_HANDLED;
}

static int tapedev_sect_wait(struct tapedev_section *sect)
{
	unsigned long timeout = msecs_to_jiffies(TIMEOUT_MS);

	if (!wait_for_completion_timeout(&sect->sect_done, timeout)) {
		dev_err(sect->parent->dev, "TIMEOUT!!!\n");
		return -ETIMEDOUT;
	}

	return 0;
}

static int tapedev_sect_cmd(struct tapedev_section *sect, u32 cmd)
{
	sect->sect_error = false;
	reinit_completion(&sect->sect_done);
	iowrite32(cmd, sect->base_addr + TAPEDEV_SECT_CMD_ADDR);
	return tapedev_sect_wait(sect);
}

static int tapedev_take_tape(struct tapedev_section *sect, u32 tape_no)
{
	u32 take_cmd = TAPEDEV_CMD_TAKE_TAPE | (tape_no << 8);
	sect->current_tape = tape_no;
	return tapedev_sect_cmd(sect, take_cmd);
}

static int tapedev_rewind(struct tapedev_section *sect)
{
	return tapedev_sect_cmd(sect, TAPEDEV_CMD_REWIND);
}

static int tapedev_eject(struct tapedev_section *sect)
{
	sect->current_tape = 0;
	return tapedev_sect_cmd(sect, TAPEDEV_CMD_EJECT_TAPE);
}

static int tapedev_fast_fwd(struct tapedev_section *sect, u32 blocks) 
{
	u32 ffwd_cmd = TAPEDEV_CMD_FAST_FWD | (blocks << 8);
	return tapedev_sect_cmd(sect, ffwd_cmd);
}

static int tapedev_read(struct tapedev_section *sect, u32 pt_blks) 
{
	/* since we refill the whole PT each time, offset is 0 */

	u32 read_cmd = TAPEDEV_CMD_READ | (pt_blks << 8) | (0 << 23);
	return tapedev_sect_cmd(sect, read_cmd);
}

static int tapedev_write(struct tapedev_section *sect, u32 pt_blks) 
{
	/* same here*/
	u32 write_cmd = TAPEDEV_CMD_WRITE | (pt_blks << 8) | (0 << 23);
	return tapedev_sect_cmd(sect, write_cmd);
}

static inline u64 tapedev_pt_entry(dma_addr_t dma, u32 blocks)
{
    u32 hi = (u32)(dma >> 9);
    u32 lo = blocks;
    return ((u64)hi << 32) | lo;
}

/* ====== READ AND WRITE ====== */

static blk_status_t tapedev_handle_cmd(struct tapedev_section *sect, struct request *rq) 
{
	struct tapedev_cmd *cmd  = blk_mq_rq_to_pdu(rq);
	u32  blocksize           = sect->blocksize;
	u32  tape_blocks         = sect->tape_size / blocksize;
	u64 start_blk		 = (blk_rq_pos(rq) << SECTOR_SHIFT) / blocksize;
	u32 total_blks 		 = blk_rq_bytes(rq) / blocksize;

	bool is_write            = (req_op(rq) == REQ_OP_WRITE);
    	u8   raw_cmd             = is_write ? TAPEDEV_CMD_WRITE : TAPEDEV_CMD_READ;
	struct device      *ddev = sect->parent->dev;

	u32  sg_blk_off = 0;
	int  sg_idx     = 0;
	blk_status_t status = BLK_STS_OK;

	int err;

	u64 blk = start_blk;

	/* One request can span across more than one tape */
	while (total_blks > 0) {
		u32 tape_no    = (u32)(blk / tape_blocks) + 1;
		u32 blk_in_tape = (u32)(blk % tape_blocks);

		if (tape_no > sect->num_tapes) {
			status = BLK_STS_IOERR;
			break;
		}

		err = tapedev_take_tape(sect, tape_no);
		if (err) {
			status = BLK_STS_IOERR;
			break;
		}

		err = tapedev_rewind(sect);
		if (err) {
			tapedev_eject(sect);
			status = BLK_STS_IOERR;
			break;
		}

		if (blk_in_tape > 0) {
			err = tapedev_fast_fwd(sect, blk_in_tape);
			if (err) {
				tapedev_eject(sect);
				status = BLK_STS_IOERR;
				break;
			}
		}

		/* How many blocks to transfer on this tape in this pass */
		u32 tape_remaining = tape_blocks - blk_in_tape;
		u32 blks_this_tape = min(total_blks, tape_remaining);

		u32 blks_done = 0;

		while (blks_done < blks_this_tape) {
			u32 pt_entry_cnt = 0;
			u32 pt_blks      = 0;

			/*
			 Each sg entry may be larger than one block
			 we track our position with sg_blk_off.
			*/
			while (pt_entry_cnt < PT_ENTRIES &&
				pt_blks < (blks_this_tape - blks_done) &&
				pt_blks < MAX_CMD_BLOCKS &&
				sg_idx < cmd->dma_nents)
			{
				struct scatterlist *sg = &cmd->sg[sg_idx];
				dma_addr_t dma   = sg_dma_address(sg) +
						(dma_addr_t)sg_blk_off * blocksize;
				u32 sg_total_blks = sg_dma_len(sg) / blocksize;
				u32 avail         = sg_total_blks - sg_blk_off;
				u32 limit_tape = blks_this_tape - blks_done - pt_blks;
		
				u32 limit_hw = MAX_CMD_BLOCKS - pt_blks;
				
				u32 can_use = min3(avail, limit_tape, limit_hw);

				WARN_ON(!IS_ALIGNED(dma, DMA_ALIGNMENT));

				cmd->pt_cpu[pt_entry_cnt] = tapedev_pt_entry(dma, can_use);
				pt_entry_cnt++;
				pt_blks    += can_use;
				sg_blk_off += can_use;

				if (sg_blk_off >= sg_total_blks) {
				sg_idx++;
				sg_blk_off = 0;
				}
			}

			if (!pt_entry_cnt)
				break;

			memset(&cmd->pt_cpu[pt_entry_cnt], 0,
				(PT_ENTRIES - pt_entry_cnt) * sizeof(u64));
			
			tapedev_sect_buffer_ptr(sect->base_addr, cmd->pt_dma);


			if (raw_cmd == TAPEDEV_CMD_READ) {
				err = tapedev_read(sect, pt_blks);
			} else if (raw_cmd == TAPEDEV_CMD_WRITE) {
				err = tapedev_write(sect, pt_blks);
			}

			if (err) {
				status = BLK_STS_IOERR;
				goto eject;
			}

			blks_done  += pt_blks;
		}

		blks_this_tape = blks_done;
	eject:
		tapedev_sect_cmd(sect, TAPEDEV_CMD_EJECT_TAPE);

		if (status != BLK_STS_OK)
			break;

		blk         += blks_done;
		total_blks  -= blks_done;
	}

	dma_free_coherent(ddev, PT_SIZE, cmd->pt_cpu, cmd->pt_dma);
	dma_unmap_sg(ddev, cmd->sg, cmd->nents,
			is_write ? DMA_TO_DEVICE : DMA_FROM_DEVICE);

	return status;
}

static blk_status_t tapedev_queue_rq(struct blk_mq_hw_ctx *hctx,
				  const struct blk_mq_queue_data *bd)
{
	struct request 		*rq   = bd->rq;
	struct tapedev_section 	*sect = hctx->queue->tag_set->driver_data; /* we earlier put it in */
	if (!sect)
		return BLK_STS_NOTSUPP;
	
	struct tapedev_cmd 	*cmd  = blk_mq_rq_to_pdu(rq);
	struct device 		*dev  = sect->parent->dev;

	bool is_write = (req_op(rq) == REQ_OP_WRITE);

	if (req_op(rq) != REQ_OP_READ && req_op(rq) != REQ_OP_WRITE) {
		return BLK_STS_NOTSUPP;
    	}
	
	/* init scatter-gather table and fill it with memory pages from the request */
	sg_init_table(cmd->sg, MAX_SEGMENTS);

	cmd->nents = blk_rq_map_sg(rq, cmd->sg);
	if (cmd->nents <= 0) 
		return BLK_STS_IOERR;

	/* translate it into device-readable addresses */
	cmd->dma_nents = dma_map_sg(dev, cmd->sg, cmd->nents,
				is_write ? DMA_TO_DEVICE : DMA_FROM_DEVICE);
	if (!cmd->dma_nents) {
		dev_err(dev, "DMA map failed\n");
		return BLK_STS_IOERR;
	}

	/* Space for the pagetable */
	cmd->pt_cpu = dma_alloc_coherent(dev, PT_SIZE, &cmd->pt_dma, GFP_KERNEL);
	if (!cmd->pt_cpu) {
		dma_unmap_sg(dev, cmd->sg, cmd->nents,
			is_write ? DMA_TO_DEVICE : DMA_FROM_DEVICE);
		return BLK_STS_RESOURCE;
	}

	blk_mq_start_request(rq);

	cmd->error = tapedev_handle_cmd(sect, rq);

	blk_mq_end_request(rq, cmd->error);

	return BLK_STS_OK;
}

static const struct blk_mq_ops tapedev_mq_ops = {
	.queue_rq       = tapedev_queue_rq,
};

/* ====== IOCTL ====== */

static int tapedev_ioctl(struct block_device *bdev, blk_mode_t mode,
			unsigned cmd, unsigned long arg) 
{
	struct tapedev_section *sect = bdev->bd_disk->private_data;
        struct request_queue *q;
        int ret = 0;
        unsigned int memflag;

        if (!sect)
                return -ENODEV;

        q = sect->disk->queue;

	mutex_lock(&sect->ioctl_mutex);

	switch (cmd) {
		case TAPEDEV_IOCTL_GET_INFO: {
			struct tapedev_sect_info info; 
			
			info.tapes = sect->num_tapes;
			info.tape_type = sect->tape_type;
			
			info.current_tape = sect->current_tape; 

			if (copy_to_user((void __user *)arg, &info, sizeof(info))) {
				return -EFAULT;
			}
			break;
		}
		case TAPEDEV_IOCTL_EJECT_TAPE: {
			memflag = blk_mq_freeze_queue(q);
			ret = tapedev_eject(sect);
			blk_mq_unfreeze_queue(q, memflag);
			break;
		}
		default:
			ret = -ENOTTY;
			break;
	}

	mutex_unlock(&sect->ioctl_mutex);

	return ret;
}

static const struct block_device_operations tapedev_fops = {
	.owner = THIS_MODULE,
	.ioctl = tapedev_ioctl,
};

/* ====== SYSFS ====== */

static ssize_t tape_type_show(struct device *dev, struct device_attribute *attr, char *buf) 
{
	struct gendisk *disk = dev_to_disk(dev);
	struct tapedev_section *sect = disk->private_data;
	
	return sysfs_emit(buf, "%u\n", sect->tape_type);
}
static DEVICE_ATTR_RO(tape_type);

static ssize_t tapes_show(struct device *dev, struct device_attribute *attr, char *buf) 
{
	struct gendisk *disk = dev_to_disk(dev);
	struct tapedev_section *sect = disk->private_data;
	
	return sysfs_emit(buf, "%u\n", sect->num_tapes);
}
static DEVICE_ATTR_RO(tapes);

static ssize_t current_tape_show(struct device *dev, struct device_attribute *attr, char *buf) 
{
	struct gendisk *disk = dev_to_disk(dev);
	struct tapedev_section *sect = disk->private_data;
	
	return sysfs_emit(buf, "%d\n", sect->current_tape);
}
static DEVICE_ATTR_RO(current_tape);

static struct attribute *tape_attrs[] = {
	&dev_attr_tape_type.attr,
	&dev_attr_tapes.attr,
	&dev_attr_current_tape.attr,
	NULL,
};

static const struct attribute_group tape_attr_group = {
	.name = "tape",
	.attrs = tape_attrs,
};

/* ====== PROBE FUNCTION ====== */

static int priv_init(struct device *dev, struct tapedev_device** priv) 
{
	*priv = devm_kzalloc(dev, sizeof(**priv), GFP_KERNEL);
	if (!*priv) {
		dev_err(dev, "Memory allocation failed\n");
		return -ENOMEM;
	}
	(*priv)->dev = dev;
	init_completion(&(*priv)->init_done);

	(*priv)->dev_id = ida_alloc(&tapedev_ida, GFP_KERNEL);
	if ((*priv)->dev_id < 0) {
		dev_err(dev, "Failed to allocate device ID\n");
		return (*priv)->dev_id;
	}

	(*priv)->blocksize = TAPEDEV_SECT_MIN_BLOCKSIZE;
	return 0;
}

static int pci_init(struct tapedev_device *priv) 
{
	int err;
	struct pci_dev *dev;

	dev = to_pci_dev(priv->dev);

	err = pcim_enable_device(dev);
	if (err) {
		return err;
	}

	/* Give the device ability to use DMA */
	pci_set_master(dev);

	err = dma_set_mask_and_coherent(&dev->dev, DMA_BIT_MASK(41));
	if (err) {
		dev_err(&dev->dev, "No suitable DMA addressing available\n");
		return err;
	}

	pci_try_set_mwi(dev);

	priv->base_addr = pcim_iomap_region(dev, 0, "tapedev");
	if (IS_ERR(priv->base_addr)) {
		dev_err(&dev->dev, "Reserving iomap region failed\n");
		return PTR_ERR(priv->base_addr);
	}

	err = pci_alloc_irq_vectors(dev, 1, 1, PCI_IRQ_ALL_TYPES);
	if (err < 0) {
		dev_err(&dev->dev, "IRQ vectors allocation failed\n");
		return err;
	}

	err = devm_request_irq(&dev->dev,
				pci_irq_vector(dev, 0),
				tapedev_irq_handler,
				IRQF_SHARED,
				"tapedev",
				priv);
	if (err < 0) {
		dev_err(&dev->dev, "Request IRQ failed\n");
		pci_free_irq_vectors(dev);
		return err;
	}

	return 0;
}

static int tapedev_init(struct tapedev_device *priv) 
{
	
	tapedev_irq_clear_all(priv->base_addr);

	unsigned long mask = 0xFFFFFFFF;
	mask &= ~BIT(TAPEDEV_IRQ_INIT_DONE);
	mask &= ~BIT(TAPEDEV_IRQ_HW_ERROR);
	for (int n = 0; n < 8; n++) {
		mask &= ~tapedev_sect_done_bits[n];
		mask &= ~tapedev_sect_error_bits[n];
	}
	tapedev_set_irq_mask(priv->base_addr, mask);


	return tapedev_enable_wait(priv, TIMEOUT_MS);
}

static int tapedev_init_tag_set(struct tapedev_section *sect)
{
	sect->tag_set.ops = &tapedev_mq_ops;
	sect->tag_set.nr_hw_queues = 1;
	sect->tag_set.queue_depth = 1;
	sect->tag_set.numa_node = NUMA_NO_NODE;
	sect->tag_set.flags = BLK_MQ_F_BLOCKING;
	sect->tag_set.cmd_size = sizeof(struct tapedev_cmd);
	sect->tag_set.driver_data = sect;

	return blk_mq_alloc_tag_set(&sect->tag_set);
}

static int tapedev_init_main_disk(struct tapedev_device *priv) 
{
	int err;
	sector_t total_capacity = 0;
	int i;

	for (i = 0; i < priv->num_sections; i++) {
		struct tapedev_section *sect = &priv->sections_arr[i];
		total_capacity += (sect->num_tapes * sect->tape_size) / 512;
	}

	priv->tag_set.ops = &tapedev_mq_ops;
	priv->tag_set.nr_hw_queues = 1;
	priv->tag_set.queue_depth = 1;
	priv->tag_set.numa_node = NUMA_NO_NODE;
	priv->tag_set.flags = BLK_MQ_F_BLOCKING;
	priv->tag_set.cmd_size = sizeof(struct tapedev_cmd);
	priv->tag_set.driver_data = NULL;

	err = blk_mq_alloc_tag_set(&priv->tag_set);
	if (err) {
		dev_err(priv->dev, "Tag set allocation failed for main disk\n");
		return err;
	}

	struct queue_limits lim = {
		.logical_block_size     = priv->blocksize,
		.physical_block_size    = priv->blocksize, 
		.max_segments           = MAX_SEGMENTS,
		.max_hw_sectors         = UINT_MAX,
		.max_segment_size       = UINT_MAX,
		.dma_alignment          = DMA_ALIGNMENT - 1,
	};

	priv->disk = blk_mq_alloc_disk(&priv->tag_set, &lim, priv);
	if (IS_ERR(priv->disk)) {
		err = PTR_ERR(priv->disk);
		dev_err(priv->dev, "Disk allocation failed for main disk\n");
		goto err_tag_set;
	}

	priv->disk->flags = GENHD_FL_NO_PART;
	priv->disk->fops = &tapedev_fops;
	priv->disk->private_data = NULL;
	
	snprintf(priv->disk->disk_name, DISK_NAME_LEN, "tapedev%d", priv->dev_id);

	set_capacity(priv->disk, total_capacity);

	err = add_disk(priv->disk);
	if (err) {
		dev_err(priv->dev, "Failed to add main disk\n");
		goto err_put_disk;
	}

	return 0;

err_put_disk:
	put_disk(priv->disk);
err_tag_set:
	blk_mq_free_tag_set(&priv->tag_set);
	return err;
}

static int tapedev_init_disk(struct tapedev_section *sect) 
{
	int err;

	struct queue_limits lim = {
		.logical_block_size	= sect->blocksize,
		.physical_block_size	= sect->blocksize,
		.max_segments		= MAX_SEGMENTS,
		.max_hw_sectors		= UINT_MAX,
		.max_segment_size       = UINT_MAX,
		.dma_alignment		= DMA_ALIGNMENT - 1,
	};

	sect->disk = blk_mq_alloc_disk(&sect->tag_set, &lim, sect);
	if (IS_ERR(sect->disk)) {
		return PTR_ERR(sect->disk);
	}

	sect->disk->flags = GENHD_FL_NO_PART;
	sect->disk->fops = &tapedev_fops;
	sect->disk->private_data = sect;
	
	snprintf(sect->disk->disk_name, DISK_NAME_LEN, "tapedev%ds%d", sect->parent->dev_id, sect->sect_id);

	set_capacity(sect->disk, (sect->num_tapes * sect->tape_size) / 512);

	err = add_disk(sect->disk);
	if (err) {
		put_disk(sect->disk);
		return err;
	}

	return 0;
}

static int section_init(struct tapedev_device *priv, int idx) 
{
	struct tapedev_section *sect;
	u32 sections;
	void __iomem *base_addr;
	u32 num_tapes;
	u32 tape_size;
	u32 blocksize;
	int err;

	sect = &priv->sections_arr[idx];
	sections = priv->num_sections;

	sect->parent = priv;
	sect->sect_id = idx;

	base_addr = tapedev_sect_base(priv->base_addr, idx);

	num_tapes = tapedev_sect_tapes(base_addr);
	if (!num_tapes) {
		dev_err(priv->dev, "Device reported 0 tapes in section %d\n", idx);
		return -ENODEV;
	}

	tape_size  = tapedev_sect_tape_size(base_addr, &sect->tape_type);
	if (!tape_size) {
		dev_err(priv->dev, "Device reported invalid tapesize in section %d\n", idx);
		return -ENODEV;
	}

	blocksize = tapedev_sect_blocksize(base_addr);
	if (!blocksize) {
		dev_err(priv->dev, "Device reported invalid blocksize in section %d\n", idx);
		return -ENODEV;
	}

	sect->base_addr = base_addr;
	sect->num_tapes = num_tapes;
	sect->tape_size = tape_size;
	sect->blocksize = blocksize;
	mutex_init(&sect->ioctl_mutex);

	sect->parent->blocksize = max(sect->blocksize, sect->parent->blocksize);

	err = tapedev_init_tag_set(sect);
	if (err < 0) {
		dev_err(priv->dev, "Tag set initialization failed in section %d\n", idx);
		return err;
	}

	init_completion(&sect->sect_done);

	err = tapedev_init_disk(sect);
	if (err < 0) {
		dev_err(priv->dev, "Disk initialization failed in section %d\n", idx);
		blk_mq_free_tag_set(&sect->tag_set);
		return err;
	}

	err = sysfs_create_group(&disk_to_dev(sect->disk)->kobj, &tape_attr_group);
	if (err) {
		dev_err(priv->dev, "Failed to create sysfs tape group for section %d\n", sect->sect_id);
		del_gendisk(sect->disk);
		put_disk(sect->disk);
		blk_mq_free_tag_set(&sect->tag_set);
		return err;
	}

	return 0;

}

static void cleanup_sections(struct tapedev_device *priv, int last_section) 
{
	for (int i = 0; i < last_section; i++) {
		sysfs_remove_group(&disk_to_dev(priv->sections_arr[i].disk)->kobj, &tape_attr_group);
		del_gendisk(priv->sections_arr[i].disk);
		put_disk(priv->sections_arr[i].disk);
		blk_mq_free_tag_set(&priv->sections_arr[i].tag_set);
	}
}

static int sections_init(struct tapedev_device *priv) 
{
	u32 sections;
	int err;
	struct pci_dev *dev;

	dev = to_pci_dev(priv->dev);

	sections = tapedev_sections(priv->base_addr);
	if (!sections || sections > 8) {
		dev_err(&dev->dev, "Device reported 0 sections\n");
		return -ENODEV;
	}

	priv->num_sections = sections;
	
	for (int i = 0; i < sections; i++) {
		err = section_init(priv, i);
		if (err < 0) {
			cleanup_sections(priv, i);
			return err;
		}
	}

	return 0;
}

static int tapedev_probe(struct pci_dev *dev, const struct pci_device_id *id) 
{
	struct tapedev_device *priv;
	int err;

	dev_info(&dev->dev, "Entering the probe function\n");

	err = priv_init(&dev->dev, &priv);
	if (err < 0)
		return err;

	err = pci_init(priv);
	if (err < 0)
		goto err_ida;

	err = tapedev_init(priv);
	if (err < 0)
		goto err_pci;

	tapedev_major = register_blkdev(0, "tapedev");
	if (tapedev_major < 0) {
		goto err_tapedev;
	}

	err = sections_init(priv);
	if (err < 0)
		goto err_blkdev;

	err = tapedev_init_main_disk(priv);
	if (err < 0)
		goto err_sections;

	pci_set_drvdata(dev, priv);

	dev_info(&dev->dev, "Tapedev probed successfully\n");
	return 0;

err_sections:
	cleanup_sections(priv, priv->num_sections);
err_blkdev:
	unregister_blkdev(tapedev_major, "tapedev");
err_tapedev:
	tapedev_disable(priv->base_addr);
	tapedev_set_irq_mask(priv->base_addr, 0xFFFFFFFF);
	tapedev_irq_clear_all(priv->base_addr);
err_pci:
	pci_clear_master(dev);
	pci_clear_mwi(dev);
	devm_free_irq(&dev->dev, pci_irq_vector(dev, 0), priv);
	pci_free_irq_vectors(dev);
err_ida:
	ida_free(&tapedev_ida, priv->dev_id);
	
	return err;
}

static void tapedev_remove(struct pci_dev *dev) 
{
	struct tapedev_device *priv = pci_get_drvdata(dev);

	if (!priv)
		return;

	if (priv->disk) {
		del_gendisk(priv->disk);
		put_disk(priv->disk);
		blk_mq_free_tag_set(&priv->tag_set);
	}

	cleanup_sections(priv, priv->num_sections);

	unregister_blkdev(tapedev_major, "tapedev");

	tapedev_disable(priv->base_addr);
	tapedev_set_irq_mask(priv->base_addr, 0xFFFFFFFF);
	tapedev_irq_clear_all(priv->base_addr);

	devm_free_irq(&dev->dev, pci_irq_vector(dev, 0), priv);
	pci_free_irq_vectors(dev);

	pci_clear_master(dev);
	pci_clear_mwi(dev);

	ida_free(&tapedev_ida, priv->dev_id);

	dev_info(&dev->dev, "Tapedev removed successfully\n");
}

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Hubert Zientara");
MODULE_DESCRIPTION("Driver for the PCI tape device.");

MODULE_DEVICE_TABLE(pci, tapedev_ids);

static struct pci_driver tapedev_pci_driver = {
	.name = "tapedev",
	.id_table = tapedev_ids,
	.probe = tapedev_probe,
	.remove = tapedev_remove,
};

static int __init tapedev_init_module(void)
{
    return pci_register_driver(&tapedev_pci_driver);
}

static void __exit tapedev_exit_module(void)
{
    pci_unregister_driver(&tapedev_pci_driver);

    ida_destroy(&tapedev_ida);
}

module_init(tapedev_init_module);
module_exit(tapedev_exit_module);
