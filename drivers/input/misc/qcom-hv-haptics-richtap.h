/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * AAC RichTap interface for the PMIC haptics: /dev/aw8697_haptic, an ioctl
 * plus mmap'd stream ring consumed by the vendor RichTap vibrator HAL.
 * Ported from Nothing's 5.4 qcom-hv-haptics.c; included before probe.
 */

/*
 * The ring is shared with userspace, so nothing in it is trusted: lengths
 * are bounds-checked and the ring is walked by index, never by the
 * (userspace-visible) next pointers.
 */
static struct mmap_buf_format *richtap_next_buf(struct haptics_chip *chip,
		struct mmap_buf_format *buf)
{
	return (buf + 1 == chip->start_buf + RICHTAP_MMAP_BUF_SUM) ?
			chip->start_buf : buf + 1;
}

static int richtap_buf_len(struct mmap_buf_format *buf)
{
	int16_t len = READ_ONCE(buf->length);

	return (len < 0 || len > RICHTAP_MMAP_BUF_SIZE) ? -EINVAL : len;
}

static void richtap_clean_buf(struct haptics_chip *chip, int status)
{
	struct mmap_buf_format *opbuf = chip->start_buf;
	int i;

	for (i = 0; i < RICHTAP_MMAP_BUF_SUM; i++, opbuf++) {
		opbuf->status = status;
		opbuf->length = 0;
	}
}

static int richtap_get_lra_frequency_hz(struct haptics_chip *chip, u32 *val)
{
	if (chip->config.cl_t_lra_us == 0)
		return -EINVAL;

	*val = USEC_PER_SEC / chip->config.cl_t_lra_us;
	return 0;
}

static int richtap_rc_clk_disable(struct haptics_chip *chip)
{
	u8 val = CAL_RC_CLK_DISABLED_VAL << CAL_RC_CLK_SHIFT;

	return haptics_masked_write(chip, chip->cfg_addr_base,
			HAP_CFG_CAL_EN_REG, CAL_RC_CLK_MASK, val);
}

static int richtap_set_fifo(struct haptics_chip *chip, struct fifo_cfg *fifo)
{
	struct fifo_play_status *status = &chip->play.fifo_status;
	u32 num;
	int rc, available;

	if (atomic_read(&status->is_busy) == 1) {
		dev_err(chip->dev, "FIFO is busy\n");
		return -EBUSY;
	}

	rc = haptics_set_fifo_playrate(chip, fifo->period_per_s);
	if (rc < 0)
		return rc;

	atomic_set(&status->written_done, 0);
	atomic_set(&status->cancelled, 0);
	status->samples_written = 0;

	/* First chunk now, the rest from the FIFO-empty IRQ while streaming */
	num = min_t(u32, fifo->num_s, get_max_fifo_samples(chip));
	available = haptics_get_available_fifo_memory(chip);
	if (available < 0)
		return available;

	num = min_t(u32, available, num);
	rc = haptics_update_fifo_samples(chip, fifo->samples, num, false);
	if (rc < 0) {
		dev_err(chip->dev, "write FIFO samples failed, rc=%d\n", rc);
		return rc;
	}

	atomic_set(&status->is_busy, 1);
	status->samples_written = num;

	/* The FIFO-empty IRQ is enabled once playing starts */
	return haptics_set_fifo_empty_threshold(chip, RICHTAP_FIFO_THRESH);
}

static void richtap_stop_stream(struct haptics_chip *chip)
{
	richtap_clean_buf(chip, MMAP_BUF_DATA_FINISHED);
	mutex_lock(&chip->play.lock);
	atomic_set(&chip->play.fifo_status.written_done, 1);
	haptics_set_fifo_empty_threshold(chip, 0);
	haptics_stop_fifo_play(chip);
	atomic_set(&chip->richtap_mode, false);
	mutex_unlock(&chip->play.lock);
}

static void richtap_erase_work_proc(struct work_struct *work)
{
	struct haptics_chip *chip = container_of(work,
			struct haptics_chip, richtap_erase_work);
	u8 count = 5;
	u32 fill = 0;
	int rc;

	/* Let the loaded samples drain first; RTP clicks run with richtap_mode clear */
	while (count--) {
		rc = haptics_get_fifo_fill_status(chip, &fill);
		if (rc < 0 || atomic_read(&chip->play.fifo_status.is_busy) == 0)
			return;
		if (fill < 24)
			break;
		/* ms left at the 24 kHz play rate */
		fill = fill / 24 * 1000;
		usleep_range(fill + 25, fill + 30);
	}

	dev_dbg(chip->dev, "richtap erase: fill=%u\n", fill);
	mutex_lock(&chip->play.lock);
	richtap_clean_buf(chip, MMAP_BUF_DATA_FINISHED);
	atomic_set(&chip->play.fifo_status.written_done, 1);
	haptics_set_fifo_empty_threshold(chip, 0);
	haptics_stop_fifo_play(chip);
	atomic_set(&chip->richtap_mode, false);
	mutex_unlock(&chip->play.lock);
}

static int richtap_playback(struct haptics_chip *chip)
{
	struct haptics_play_info *play = &chip->play;
	int rc;

	rc = haptics_enable_play(chip, true);
	if (rc < 0)
		return rc;

	if (play->pattern_src == FIFO)
		haptics_fifo_empty_irq_config(chip, true);

	return 0;
}

static int richtap_load_prebake(struct haptics_chip *chip, u8 *data, u32 length)
{
	struct haptics_play_info *play = &chip->play;
	struct fifo_cfg *fifo;
	int rc;

	if (!chip->custom_effect || !chip->custom_effect->fifo)
		return -ENOMEM;
	fifo = chip->custom_effect->fifo;

	rc = haptics_convert_sample_period(chip, RICHTAP_PLAY_RATE_HZ);
	if (rc < 0) {
		dev_err(chip->dev, "richtap: unsupported play rate %d Hz\n",
				RICHTAP_PLAY_RATE_HZ);
		return rc;
	}

	mutex_lock(&play->lock);

	fifo->period_per_s = rc;
	fifo->num_s = length;
	kfree(fifo->samples);
	fifo->samples = kmemdup(data, length, GFP_KERNEL);
	if (!fifo->samples) {
		rc = -ENOMEM;
		goto unlock;
	}

	play->effect = chip->custom_effect;
	play->brake = NULL;

	/* The RichTap HAL sends no gain; use the tuned vmax, else the DT one */
	play->vmax_mv = chip->richtap_vmax_mv ? chip->richtap_vmax_mv : chip->config.vmax_mv;

	rc = haptics_set_vmax_mv(chip, play->vmax_mv);
	if (rc < 0)
		goto cleanup;

	rc = haptics_enable_autores(chip, false);
	if (rc < 0)
		goto cleanup;

	/* Toggle HAPTICS_EN for a clean FIFO start point */
	rc = haptics_toggle_module_enable(chip);
	if (rc < 0)
		goto cleanup;

	play->pattern_src = FIFO;
	rc = richtap_set_fifo(chip, play->effect->fifo);
	if (rc < 0)
		goto cleanup;

	mutex_unlock(&play->lock);
	return 0;

cleanup:
	kfree(fifo->samples);
	fifo->samples = NULL;
unlock:
	mutex_unlock(&play->lock);
	return rc;
}

/* Power up the rail and boost, then start the FIFO that was just loaded */
static int richtap_start_play(struct haptics_chip *chip)
{
	int rc;

	rc = haptics_enable_hpwr_vreg(chip, true);
	if (rc < 0) {
		dev_err(chip->dev, "richtap: enable hpwr_vreg failed, rc=%d\n", rc);
		return rc;
	}

	rc = haptics_wait_hboost_ready(chip);
	if (rc < 0) {
		schedule_work(&chip->richtap_erase_work);
		return rc;
	}

	rc = richtap_playback(chip);
	if (rc < 0)
		dev_err(chip->dev, "richtap: playback failed, rc=%d\n", rc);

	return rc;
}

static void richtap_work_proc(struct work_struct *work)
{
	struct haptics_chip *chip = container_of(work,
			struct haptics_chip, richtap_stream_work);
	u32 max_samples = get_max_fifo_samples(chip);
	u32 count = 100, tmp_len = 0, retry_count = 30;
	struct mmap_buf_format *buf;
	int len;

	cancel_work_sync(&chip->richtap_erase_work);
	richtap_rc_clk_disable(chip);
	atomic_set(&chip->richtap_mode, true);

	while (count-- && READ_ONCE(chip->start_buf->status) != MMAP_BUF_DATA_VALID &&
			atomic_read(&chip->richtap_mode))
		usleep_range(1000, 1001);

	len = richtap_buf_len(chip->start_buf);
	if (len <= 0 || READ_ONCE(chip->start_buf->status) != MMAP_BUF_DATA_VALID) {
		dev_err(chip->dev, "richtap: first buffer invalid (status %#x, len %d)\n",
				chip->start_buf->status, len);
		richtap_stop_stream(chip);
		return;
	}

	chip->pos = 0;
	count = 0;
	buf = chip->current_buf = chip->start_buf;
	do {
		len = richtap_buf_len(buf);
		if (len < 0) {
			dev_err(chip->dev, "richtap: bad buffer length\n");
			richtap_stop_stream(chip);
			return;
		}

		if (READ_ONCE(buf->status) == MMAP_BUF_DATA_VALID && len != 0) {
			if (tmp_len + len > max_samples) {
				memcpy(&chip->rtp_ptr[tmp_len], buf->data,
						max_samples - tmp_len);
				chip->pos = max_samples - tmp_len;
				tmp_len = max_samples;
			} else {
				memcpy(&chip->rtp_ptr[tmp_len], buf->data, len);
				tmp_len += len;
				buf->status = MMAP_BUF_DATA_INVALID;
				buf->length = 0;
				chip->pos = 0;
				buf = richtap_next_buf(chip, buf);
			}
		} else if (READ_ONCE(buf->status) == MMAP_BUF_DATA_FINISHED) {
			break;
		} else {
			usleep_range(1000, 1001);
		}
		chip->current_buf = buf;
	} while (tmp_len < max_samples && count++ < retry_count &&
			atomic_read(&chip->richtap_mode));
	chip->current_buf = buf;

	if (richtap_load_prebake(chip, chip->rtp_ptr, tmp_len) < 0) {
		dev_err(chip->dev, "richtap: upload FIFO data failed\n");
		return;
	}

	richtap_start_play(chip);
}

/*
 * Refill from the FIFO-empty IRQ while streaming; called with play.lock held.
 */
static void richtap_refill_fifo(struct haptics_chip *chip)
{
	struct mmap_buf_format *buf = chip->current_buf;
	int num_rt, num_val, len, pos = 0, retry = 3, rc;

	num_rt = haptics_get_available_fifo_memory(chip);
	if (num_rt == get_max_fifo_samples(chip)) {
		dev_dbg(chip->dev, "richtap: FIFO stopped, waiting for next play\n");
		return;
	}
	if (num_rt < 0) {
		dev_err(chip->dev, "richtap: get FIFO memory failed, %d\n", num_rt);
		goto erase;
	}
	/* Qualcomm: refill in 4-byte bursts */
	num_rt -= num_rt % HAP_PTN_FIFO_DIN_NUM;

	do {
		len = richtap_buf_len(buf);
		if (len < 0 || len < chip->pos) {
			dev_err(chip->dev, "richtap: length error, pos=%d length=%d\n",
					chip->pos, len);
			goto erase;
		}

		if (READ_ONCE(buf->status) == MMAP_BUF_DATA_VALID) {
			num_val = len - chip->pos;
			if (num_rt >= num_val) {
				memcpy(&chip->rtp_ptr[pos], &buf->data[chip->pos], num_val);
				pos += num_val;
				num_rt -= num_val;
				buf->status = MMAP_BUF_DATA_INVALID;
				buf->length = 0;
				buf = richtap_next_buf(chip, buf);
				chip->pos = 0;
			} else {
				memcpy(&chip->rtp_ptr[pos], &buf->data[chip->pos], num_rt);
				chip->pos += num_rt;
				pos += num_rt;
				num_rt = 0;
			}
		} else if (READ_ONCE(buf->status) == MMAP_BUF_DATA_FINISHED) {
			break;
		} else if (retry-- <= 0) {
			dev_err(chip->dev, "richtap: no data in time\n");
			break;
		} else {
			usleep_range(1000, 1001);
		}
	} while (num_rt > 0 && atomic_read(&chip->richtap_mode));
	chip->current_buf = buf;

	if (pos != 0) {
		rc = haptics_update_fifo_samples(chip, chip->rtp_ptr, pos, true);
		if (rc < 0) {
			dev_err(chip->dev, "richtap: update FIFO failed, rc=%d\n", rc);
			goto erase;
		}
	}

	if (READ_ONCE(buf->status) != MMAP_BUF_DATA_VALID)
		goto erase;

	return;
erase:
	schedule_work(&chip->richtap_erase_work);
}

static int richtap_file_open(struct inode *inode, struct file *file)
{
	if (!phapchip)
		return -ENODEV;

	file->private_data = phapchip;
	return 0;
}

static long richtap_rtp_mode(struct haptics_chip *chip, unsigned long arg)
{
	u32 tmp;
	int ret;

	if (copy_from_user(chip->rtp_ptr, (void __user *)arg,
			RICHTAP_MMAP_BUF_SIZE * RICHTAP_MMAP_BUF_SUM))
		return -EFAULT;

	tmp = *(u32 *)chip->rtp_ptr;
	if (tmp > RICHTAP_MMAP_BUF_SIZE * RICHTAP_MMAP_BUF_SUM - 4) {
		dev_err(chip->dev, "richtap: RTP data length error %u\n", tmp);
		return -EINVAL;
	}

	mutex_lock(&chip->play.lock);
	haptics_stop_fifo_play(chip);
	atomic_set(&chip->play.fifo_status.written_done, 1);
	atomic_set(&chip->richtap_mode, false);
	mutex_unlock(&chip->play.lock);
	richtap_rc_clk_disable(chip);

	ret = richtap_load_prebake(chip, &chip->rtp_ptr[4], tmp);
	if (ret < 0) {
		dev_err(chip->dev, "richtap: upload FIFO data failed\n");
		return ret;
	}

	ret = richtap_start_play(chip);
	schedule_work(&chip->richtap_erase_work);
	return ret;
}

static long richtap_file_unlocked_ioctl(struct file *file, unsigned int cmd,
		unsigned long arg)
{
	struct haptics_chip *chip = file->private_data;
	u32 tmp;
	long ret = 0;

	mutex_lock(&chip->richtap_lock);
	switch (cmd) {
	case RICHTAP_GET_HWINFO:
		tmp = RICHTAP_AW_8697;
		if (copy_to_user((void __user *)arg, &tmp, sizeof(u32)))
			ret = -EFAULT;
		break;
	case RICHTAP_RTP_MODE:
		ret = richtap_rtp_mode(chip, arg);
		break;
	case RICHTAP_OFF_MODE:
	case RICHTAP_F0_UPDATE:
		break;
	case RICHTAP_GET_F0:
		ret = richtap_get_lra_frequency_hz(chip, &tmp);
		if (ret < 0) {
			dev_err(chip->dev, "richtap: get f0 failed, ret=%ld\n", ret);
			break;
		}
		tmp *= 10;	/* the HAL wants f0 in 0.1 Hz */
		if (copy_to_user((void __user *)arg, &tmp, sizeof(u32)))
			ret = -EFAULT;
		break;
	case RICHTAP_SETTING_GAIN:
		if (arg > 0x80)
			arg = 0x80;
		chip->play.vmax_mv = ((u32)arg * chip->config.vmax_mv) / 128;
		haptics_set_vmax_mv(chip, chip->play.vmax_mv);
		break;
	case RICHTAP_STREAM_MODE:
		atomic_set(&chip->richtap_mode, false);
		cancel_work_sync(&chip->richtap_stream_work);
		richtap_clean_buf(chip, MMAP_BUF_DATA_INVALID);
		mutex_lock(&chip->play.lock);
		atomic_set(&chip->play.fifo_status.written_done, 1);
		haptics_set_fifo_empty_threshold(chip, 0);
		haptics_stop_fifo_play(chip);
		mutex_unlock(&chip->play.lock);
		schedule_work(&chip->richtap_stream_work);
		break;
	case RICHTAP_STOP_MODE:
		atomic_set(&chip->richtap_mode, false);
		cancel_work_sync(&chip->richtap_stream_work);
		richtap_stop_stream(chip);
		break;
	default:
		dev_err(chip->dev, "richtap: unknown cmd %#x\n", cmd);
		break;
	}
	mutex_unlock(&chip->richtap_lock);

	return ret;
}

static ssize_t richtap_file_read(struct file *filp, char __user *buff,
		size_t len, loff_t *offset)
{
	return len;
}

static ssize_t richtap_file_write(struct file *filp, const char __user *buff,
		size_t len, loff_t *off)
{
	return len;
}

static int richtap_file_mmap(struct file *filp, struct vm_area_struct *vma)
{
	struct haptics_chip *chip = filp->private_data;
	unsigned long want = VM_READ | VM_WRITE | VM_SHARED;

	/* Only a shared read/write mapping of exactly the ring is allowed */
	if ((vma->vm_flags & (want | VM_EXEC)) != want)
		return -EPERM;

	if (vma->vm_end - vma->vm_start != (PAGE_SIZE << RICHTAP_MMAP_PAGE_ORDER))
		return -ENOMEM;

	return remap_pfn_range(vma, vma->vm_start,
			virt_to_phys(chip->start_buf) >> PAGE_SHIFT,
			vma->vm_end - vma->vm_start, vma->vm_page_prot);
}

static const struct file_operations richtap_fops = {
	.owner = THIS_MODULE,
	.read = richtap_file_read,
	.write = richtap_file_write,
	.mmap = richtap_file_mmap,
	.unlocked_ioctl = richtap_file_unlocked_ioctl,
	.compat_ioctl = richtap_file_unlocked_ioctl,
	.open = richtap_file_open,
};

static struct miscdevice richtap_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = RICHTAP_NAME,
	.fops = &richtap_fops,
};

static int richtap_init(struct haptics_chip *chip)
{
	int rc;

	chip->rtp_ptr = kmalloc(RICHTAP_MMAP_BUF_SIZE * RICHTAP_MMAP_BUF_SUM,
			GFP_KERNEL);
	if (!chip->rtp_ptr)
		return -ENOMEM;

	chip->start_buf = (struct mmap_buf_format *)__get_free_pages(
			GFP_KERNEL | __GFP_ZERO, RICHTAP_MMAP_PAGE_ORDER);
	if (!chip->start_buf) {
		kfree(chip->rtp_ptr);
		return -ENOMEM;
	}

	mutex_init(&chip->richtap_lock);
	INIT_WORK(&chip->richtap_stream_work, richtap_work_proc);
	INIT_WORK(&chip->richtap_erase_work, richtap_erase_work_proc);
	atomic_set(&chip->richtap_mode, false);
	chip->current_buf = chip->start_buf;

	rc = misc_register(&richtap_misc);
	if (rc < 0) {
		free_pages((unsigned long)chip->start_buf, RICHTAP_MMAP_PAGE_ORDER);
		kfree(chip->rtp_ptr);
		chip->start_buf = NULL;
		chip->rtp_ptr = NULL;
	}

	return rc;
}

static void richtap_exit(struct haptics_chip *chip)
{
	if (!chip->start_buf)
		return;

	misc_deregister(&richtap_misc);
	atomic_set(&chip->richtap_mode, false);
	cancel_work_sync(&chip->richtap_stream_work);
	cancel_work_sync(&chip->richtap_erase_work);
	free_pages((unsigned long)chip->start_buf, RICHTAP_MMAP_PAGE_ORDER);
	kfree(chip->rtp_ptr);
	chip->start_buf = NULL;
	chip->rtp_ptr = NULL;
}
