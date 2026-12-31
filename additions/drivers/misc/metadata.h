/* SPDX-License-Identifier: GPL-2.0 */
/* MTK gralloc_extra regions. Only metadata, no GED policy or GPU controls.
 * ABI: kernel_device_modules-6.6/drivers/gpu/mediatek/ged/include/ged_bridge_id.h */
#include <linux/anon_inodes.h>
#include <linux/file.h>
#include <linux/proc_fs.h>
#include <linux/slab.h>
#include <linux/compat.h>
#include <linux/mutex.h>
#include <linux/uaccess.h>
struct ge_package {
	u32 code, size;
	void __user *in;
	s32 insize;
	void __user *out;
	s32 outsize;
};
struct ge32_package { u32 code, size, in, insize, out, outsize; };
struct ge_regions {
	struct mutex lock;
	u64 id;
	u32 count, len[32];
	u8 *data[32];
};
static atomic64_t ge_id;
static int ge_release(struct inode *inode, struct file *file)
{
	struct ge_regions *r = file->private_data;
	unsigned int i;
	for (i = 0; i < r->count; ++i)
		kfree(r->data[i]);
	kfree(r);
	return 0;
}
static const struct file_operations ge_ops = {
	.owner = THIS_MODULE,
	.release = ge_release,
};
static long ge_alloc(struct ge_package *p)
{
	struct ge_regions *r;
	struct file *f;
	s32 out[2] = {0};
	int fd, i;
	u32 n;
	if (p->insize < 8 || p->outsize < sizeof(out) ||
	    copy_from_user(&n, p->in, 4))
		return -EFAULT;
	if (!n || n > 32 || p->insize < 4+n*4)
		return -EINVAL;
	r = kzalloc(sizeof(*r), GFP_KERNEL_ACCOUNT);
	if (!r)
		return -ENOMEM;
	if (copy_from_user(r->len, p->in+4, n*4)) {
		kfree(r);
		return -EFAULT;
	}
	for (i = 0; i < n; i++)
		if (r->len[i] > 8192) {
			kfree(r);
			return -EINVAL;
		}
	mutex_init(&r->lock);
	r->count = n;
	r->id = atomic64_inc_return(&ge_id);
	f = anon_inode_getfile("gralloc_extra", &ge_ops, r, O_RDONLY);
	if (IS_ERR(f)) {
		kfree(r);
		return PTR_ERR(f);
	}
	fd = get_unused_fd_flags(O_CLOEXEC);
	if (fd < 0) {
		fput(f);
		return fd;
	}
	out[0] = fd;
	if (copy_to_user(p->out, out, sizeof(out))) {
		put_unused_fd(fd);
		fput(f);
		return -EFAULT;
	}
	fd_install(fd, f);
	pr_info_once("gralloc metadata allocated (%u regions)\n", n);
	return 0;
}
static long ge_io(struct ge_package *p, unsigned int op)
{
	u32 in[4] = {0}, zero = 0;
	struct ge_regions *r;
	struct file *f;
	unsigned int i, len, off, size = op == 105 ? 4 : sizeof(in);
	int err = -EINVAL;
	if (p->insize < size || copy_from_user(in, p->in, size))
		return -EFAULT;
	f = fget(in[0]);
	if (!f)
		return -EBADF;
	if (f->f_op != &ge_ops)
		goto out;
	r = f->private_data;
	if (op == 105) {
		u64 result[2] = { r->id, 0 };
		if (p->outsize >= 12)
			err = copy_to_user(p->out, result, min_t(int, p->outsize, 16)) ? -EFAULT : 0;
		goto out;
	}
	i = in[1];
	if (i >= r->count || in[2] > 2048 || !in[3] || in[3] > 2048)
		goto out;
	off = in[2]*4;
	len = in[3]*4;
	if (off+len > r->len[i] || (op == 101 && p->outsize < 4+len) ||
	    (op == 102 && p->insize < size+len))
		goto out;
	mutex_lock(&r->lock);
	if (!r->data[i])
		r->data[i] = kzalloc(r->len[i], GFP_KERNEL_ACCOUNT);
	if (!r->data[i])
		err = -ENOMEM;
	else if (op == 101)
		err = copy_to_user(p->out+4, r->data[i]+off, len) ? -EFAULT : 0;
	else
		err = copy_from_user(r->data[i]+off, p->in+size, len) ? -EFAULT : 0;
	mutex_unlock(&r->lock);
	if (!err && copy_to_user(p->out, &zero, 4))
		err = -EFAULT;
out:
	fput(f);
	return err;
}
static long ge_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct ge_package p;
	unsigned int op = _IOC_NR(cmd);
	if (_IOC_TYPE(cmd) != 'g' || (op != 100 && op != 101 && op != 102 && op != 105))
		return -ENOTTY;
	if (in_compat_syscall()) {
		struct ge32_package q;
		if (copy_from_user(&q, compat_ptr(arg), sizeof(q)))
			return -EFAULT;
		p.in = compat_ptr(q.in);
		p.out = compat_ptr(q.out);
		p.insize = q.insize;
		p.outsize = q.outsize;
	} else if (copy_from_user(&p, (void __user *)arg, sizeof(p))) {
		return -EFAULT;
	}
	if (p.insize < 4 || p.outsize < 4 || p.insize > 16384 || p.outsize > 16384)
		return -EINVAL;
	return op == 100 ? ge_alloc(&p) : ge_io(&p, op);
}
static const struct proc_ops ge_bridge = {
	.proc_ioctl = ge_ioctl,
#ifdef CONFIG_COMPAT
	.proc_compat_ioctl = ge_ioctl,
#endif
};
