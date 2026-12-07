/**
 * @file aesdchar.c
 * @brief Functions and data related to the AESD char driver implementation
 *
 * Based on the implementation of the "scull" device driver, found in
 * Linux Device Drivers example code.
 *
 * @author Dan Walkes
 * @date 2019-10-22
 * @copyright Copyright (c) 2019
 *
 */

#include <linux/device.h>
#include <linux/module.h>
#include <linux/init.h>
#include <linux/printk.h>
#include <linux/types.h>
#include <linux/cdev.h>
#include <linux/fs.h> // file_operations
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/version.h>
#include "aesdchar.h"
#include "aesd_ioctl.h"

int aesd_major =   0; // use dynamic major
int aesd_minor =   0;

MODULE_AUTHOR("Bryson Cook");
MODULE_LICENSE("Dual BSD/GPL");

struct aesd_dev aesd_device;

static size_t aesd_buffer_size(struct aesd_circular_buffer *buffer)
{
    size_t total = 0;
    uint8_t index = buffer->out_offs;
    uint8_t count;
    uint8_t i;

    if (buffer->full) {
        count = AESDCHAR_MAX_WRITE_OPERATIONS_SUPPORTED;
    } else {
        count = (buffer->in_offs + AESDCHAR_MAX_WRITE_OPERATIONS_SUPPORTED - buffer->out_offs) % AESDCHAR_MAX_WRITE_OPERATIONS_SUPPORTED;
    }

    for (i = 0; i < count; i++) {
        total += buffer->entry[index].size;
        index = (index + 1) % AESDCHAR_MAX_WRITE_OPERATIONS_SUPPORTED;
    }

    return total;
}

int aesd_open(struct inode *inode, struct file *filp)
{
    PDEBUG("open");
    (void)inode; //unused
    filp->private_data = &aesd_device;
    return 0;
}

int aesd_release(struct inode *inode, struct file *filp)
{
    PDEBUG("release");
    (void)inode; //unused
    filp->private_data = NULL;
    return 0;
}

ssize_t aesd_read(struct file *filp, char __user *buf, size_t count,
                loff_t *f_pos)
{
    struct aesd_dev *dev = filp->private_data;
    struct aesd_buffer_entry *entry;
    size_t offset = 0;
    size_t bytes;
    ssize_t retval = 0;
    PDEBUG("read %zu bytes with offset %lld",count,*f_pos);
    // handle read
    // allow signals to interrupt
    if (mutex_lock_interruptible(&dev->lock)) return -ERESTARTSYS;
    if (*f_pos < 0) {
        retval = -EINVAL;
        goto rtn;
    }

    entry = aesd_circular_buffer_find_entry_offset_for_fpos(&dev->buffer, (size_t)*f_pos, &offset);
    // entry is NULL when *f_pos is at or past the end
    if (!entry) goto rtn; // retval is EOF

    // limit bytes to count  
    bytes = entry->size - offset;
    if (bytes > count) bytes = count;

    if (copy_to_user(buf, entry->buffptr + offset, bytes)) { // returns num of bytes not copied
        retval = -EFAULT;
        goto rtn;
    }

    // Copy successful. advance f_pos and return bytes copied
    *f_pos += bytes;
    retval = bytes;
    rtn:
        mutex_unlock(&dev->lock);
        return retval;

    return retval;
}

ssize_t aesd_write(struct file *filp, const char __user *buf, size_t count,
                loff_t *f_pos)
{
    struct aesd_dev *dev = filp->private_data;
    char *new_pending;
    size_t new_size;
    size_t start = 0;
    size_t i;
    ssize_t retval = -ENOMEM;
    PDEBUG("write %zu bytes with offset %lld",count,*f_pos);
    // handle write
    if (count == 0) return 0;
    
    if (mutex_lock_interruptible(&dev->lock)) {
        return -ERESTARTSYS; 
    }
    
    if(count > (size_t)-1 - dev->pending_size) {
        retval = -EINVAL;
        goto rtn;
    }

    new_size = dev->pending_size + count;
    new_pending = kmalloc(new_size, GFP_KERNEL);
    if (!new_pending) goto rtn;

    if (dev->pending_size) memcpy(new_pending, dev->pending, dev->pending_size);
    if (copy_from_user(new_pending + dev->pending_size, buf, count)) {
        kfree(new_pending);
        retval = -EFAULT;
        goto rtn;
    }

    kfree(dev->pending);
    dev->pending = new_pending;
    dev->pending_size = new_size;

    for (i = 0; i < dev->pending_size; i++) {
        if (dev->pending[i] == '\n') {
            size_t len = i - start + 1;
            struct aesd_buffer_entry new_entry;
            char *entry_buf = kmalloc(len, GFP_KERNEL);

            if (!entry_buf) {
                retval = -ENOMEM;
                goto rtn;
            }
        
            memcpy(entry_buf, dev->pending+start, len);
            new_entry.buffptr = entry_buf;
            new_entry.size = len;

            if (dev->buffer.full) kfree(dev->buffer.entry[dev->buffer.in_offs].buffptr);
            
            aesd_circular_buffer_add_entry(&dev->buffer, &new_entry);
            start = i + 1;
        }
    }

    if (start > 0) {
        memmove(dev->pending, dev->pending+start, dev->pending_size-start);
        dev->pending_size -= start;
    }

    *f_pos += count;
    retval = count;

    rtn:
        mutex_unlock(&dev->lock);
        return retval;

    return retval;
}

long aesd_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
    struct aesd_dev *dev = filp->private_data;
    struct aesd_seekto seekto;
    struct aesd_buffer_entry *entry;
    loff_t new_pos = 0;
    uint8_t index;
    uint8_t count;
    uint8_t i;

    if (cmd != AESDCHAR_IOCSEEKTO)
        return -ENOTTY;

    if (copy_from_user(&seekto, (const void __user *)arg, sizeof(seekto)))
        return -EFAULT;

    if (mutex_lock_interruptible(&dev->lock))
        return -ERESTARTSYS;

    if (dev->buffer.full) {
        count = AESDCHAR_MAX_WRITE_OPERATIONS_SUPPORTED;
    } else {
        count = (dev->buffer.in_offs + AESDCHAR_MAX_WRITE_OPERATIONS_SUPPORTED -
                 dev->buffer.out_offs) % AESDCHAR_MAX_WRITE_OPERATIONS_SUPPORTED;
    }

    if (seekto.write_cmd >= (uint32_t)count) {
        mutex_unlock(&dev->lock);
        return -EINVAL;
    }

    index = dev->buffer.out_offs;
    for (i = 0; i < seekto.write_cmd; i++) {
        new_pos += dev->buffer.entry[index].size;
        index = (index + 1) % AESDCHAR_MAX_WRITE_OPERATIONS_SUPPORTED;
    }

    entry = &dev->buffer.entry[index];
    if (seekto.write_cmd_offset >= entry->size) {
        mutex_unlock(&dev->lock);
        return -EINVAL;
    }

    new_pos += seekto.write_cmd_offset;
    filp->f_pos = new_pos;

    mutex_unlock(&dev->lock);
    return 0;
}

loff_t aesd_llseek(struct file *filp, loff_t offset, int whence)
{
    struct aesd_dev *dev = filp->private_data;
    loff_t new_pos;

    PDEBUG("llseek offset %lld whence %d", offset, whence);

    if (mutex_lock_interruptible(&dev->lock))
        return -ERESTARTSYS;

    switch (whence) {
        case SEEK_SET:
             new_pos = offset;
             break;
    
        case SEEK_CUR:
             new_pos = filp->f_pos + offset;
             break;
        case SEEK_END:
             new_pos = (loff_t)aesd_buffer_size(&dev->buffer) + offset;
             break;
        default:
             mutex_unlock(&dev->lock);
             return -EINVAL;
    }

    if (new_pos < 0) {
        mutex_unlock(&dev->lock);
        return -EINVAL;
    }
    
    filp->f_pos = new_pos;
    mutex_unlock(&dev->lock);

    return new_pos;
}
struct file_operations aesd_fops = {
    .owner =    THIS_MODULE,
    .read =     aesd_read,
    .write =    aesd_write,
    .open =     aesd_open,
    .release =  aesd_release,
    .llseek = aesd_llseek,
    .unlocked_ioctl = aesd_ioctl,
    .compat_ioctl = compat_ptr_ioctl, // required for kernel version 6.x and later
};

static int aesd_setup_cdev(struct aesd_dev *dev)
{
    int err, devno = MKDEV(aesd_major, aesd_minor);

    cdev_init(&dev->cdev, &aesd_fops);
    dev->cdev.owner = THIS_MODULE;
    dev->cdev.ops = &aesd_fops;
    err = cdev_add (&dev->cdev, devno, 1);
    if (err) {
        printk(KERN_ERR "Error %d adding aesd cdev", err);
    }
    return err;
}



int aesd_init_module(void)
{
    dev_t dev = 0;
    int result;
    result = alloc_chrdev_region(&dev, aesd_minor, 1,
            "aesdchar");
    aesd_major = MAJOR(dev);
    if (result < 0) {
        printk(KERN_WARNING "Can't get major %d\n", aesd_major);
        return result;
    }
    memset(&aesd_device,0,sizeof(struct aesd_dev));

    // AESD specific portion
    mutex_init(&aesd_device.lock);
    aesd_circular_buffer_init(&aesd_device.buffer);
    aesd_device.pending = NULL;
    aesd_device.pending_size = 0;

    result = aesd_setup_cdev(&aesd_device);

    if( result ) {
        unregister_chrdev_region(dev, 1);
    }
    return result;

}

void aesd_cleanup_module(void)
{
    dev_t devno = MKDEV(aesd_major, aesd_minor);
    uint8_t index;
    struct aesd_buffer_entry *entry;
    
    cdev_del(&aesd_device.cdev);

    // cleanup AESD specific porition
    kfree(aesd_device.pending);
    aesd_device.pending = NULL;
    aesd_device.pending_size = 0;

    AESD_CIRCULAR_BUFFER_FOREACH(entry, &aesd_device.buffer, index) {
        kfree(entry->buffptr);
        entry->buffptr = NULL;
        entry->size = 0;
    }

    mutex_destroy(&aesd_device.lock);

    unregister_chrdev_region(devno, 1);
}



module_init(aesd_init_module);
module_exit(aesd_cleanup_module);
