/*
 * SPDX-License-Identifier: GPL-2.0-only
 * Copyright (c) 2026 Liav A
 */

#include <linux/completion.h>
#include <linux/errno.h>
#include <linux/jiffies.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/uaccess.h>
#include <linux/wait.h>

#include "ctl_aux.h"

/* This is longer than the timeout of page I/O, because userspace might want
 * to store its bad block table before it replies.
 */
#define PROXY_CTL_AUX_TIMEOUT_MS 1000

/* Lives on the stack of the requester. It is always on one of the lists
 * below until it is answered, and only accessed with the lock being held, so
 * the requester can safely drop it after it took the lock again.
 */
struct aux_request {
	struct list_head node;
	struct proxy_ctl_event event;
	struct completion done;

	bool answered;
	int status;
	u64 result;
};

static DEFINE_MUTEX(aux_lock);
static DECLARE_WAIT_QUEUE_HEAD(aux_wait);

/* Requests that userspace didn't read yet */
static LIST_HEAD(queued_requests);
/* Requests that userspace did read, but didn't reply to yet */
static LIST_HEAD(sent_requests);

static bool aux_connected;
static u64 next_seq_num = 1;

static void answer_request_locked(
    struct aux_request *req, int status, u64 result)
{
	list_del(&req->node);
	req->answered = true;
	req->status = status;
	req->result = result;
	complete(&req->done);
}

static struct aux_request *find_sent_request_locked(
    u64 seq_num, u32 proxy_index)
{
	struct aux_request *req;

	list_for_each_entry(req, &sent_requests, node)
	{
		if (req->event.seq_num == seq_num &&
		    req->event.proxy_index == proxy_index)
			return req;
	}

	return NULL;
}

int proxy_ctl_aux_request(
    u32 proxy_index, enum proxy_ctl_event_type type, u64 arg, u64 *result)
{
	struct aux_request req = {
	    .event =
		{
		    .proxy_index = proxy_index,
		    .type = type,
		    .arg = arg,
		},
	};

	init_completion(&req.done);

	mutex_lock(&aux_lock);
	if (!aux_connected) {
		mutex_unlock(&aux_lock);
		return -ENOTCONN;
	}

	req.event.seq_num = next_seq_num++;
	list_add_tail(&req.node, &queued_requests);
	mutex_unlock(&aux_lock);

	wake_up_interruptible(&aux_wait);

	wait_for_completion_timeout(
	    &req.done, msecs_to_jiffies(PROXY_CTL_AUX_TIMEOUT_MS));

	/* Don't rely on the return value of the wait, as a reply could still
	 * arrive until we hold the lock.
	 */
	mutex_lock(&aux_lock);
	if (!req.answered) {
		list_del(&req.node);
		req.status = -ETIMEDOUT;
	}
	mutex_unlock(&aux_lock);

	if (req.status == 0)
		*result = req.result;
	return req.status;
}

void proxy_ctl_aux_connect(void)
{
	mutex_lock(&aux_lock);
	aux_connected = true;
	mutex_unlock(&aux_lock);
}

void proxy_ctl_aux_disconnect(void)
{
	struct aux_request *req;
	struct aux_request *tmp;

	mutex_lock(&aux_lock);
	aux_connected = false;

	/* Nobody is going to answer these, so don't let them wait */
	list_for_each_entry_safe(req, tmp, &queued_requests, node)
		answer_request_locked(req, -ENOTCONN, 0);
	list_for_each_entry_safe(req, tmp, &sent_requests, node)
		answer_request_locked(req, -ENOTCONN, 0);
	mutex_unlock(&aux_lock);
}

static bool has_queued_requests(void)
{
	bool ret;

	mutex_lock(&aux_lock);
	ret = !list_empty(&queued_requests);
	mutex_unlock(&aux_lock);
	return ret;
}

ssize_t proxy_ctl_aux_read(
    struct file *filp, char __user *buf, size_t count, loff_t *ppos)
{
	int ret;
	struct aux_request *req;
	struct proxy_ctl_event event;

	if (count < sizeof(event))
		return -EINVAL;

	mutex_lock(&aux_lock);
	while (list_empty(&queued_requests)) {
		mutex_unlock(&aux_lock);

		if (filp->f_flags & O_NONBLOCK)
			return -EAGAIN;

		ret = wait_event_interruptible(aux_wait, has_queued_requests());
		if (ret < 0)
			return ret;

		mutex_lock(&aux_lock);
	}

	req = list_first_entry(&queued_requests, struct aux_request, node);
	list_move_tail(&req->node, &sent_requests);
	event = req->event;
	mutex_unlock(&aux_lock);

	/* Copy without the lock, because userspace could block us here */
	if (copy_to_user(buf, &event, sizeof(event))) {
		/* Userspace never saw this event, so let it read it again */
		mutex_lock(&aux_lock);
		req = find_sent_request_locked(
		    event.seq_num, event.proxy_index);
		if (req)
			list_move(&req->node, &queued_requests);
		mutex_unlock(&aux_lock);

		wake_up_interruptible(&aux_wait);
		return -EFAULT;
	}

	return sizeof(event);
}

ssize_t proxy_ctl_aux_write(
    struct file *filp, const char __user *buf, size_t count, loff_t *ppos)
{
	struct aux_request *req;
	struct proxy_ctl_user_reply reply;

	if (count != sizeof(reply))
		return -EINVAL;

	if (copy_from_user(&reply, buf, sizeof(reply)))
		return -EFAULT;

	mutex_lock(&aux_lock);
	req = find_sent_request_locked(reply.seq_num, reply.proxy_index);
	if (!req) {
		mutex_unlock(&aux_lock);
		return -ENOENT;
	}

	answer_request_locked(req, -(int)reply.positive_errno, reply.result);
	mutex_unlock(&aux_lock);

	return sizeof(reply);
}

__poll_t proxy_ctl_aux_poll(struct file *filp, poll_table *wait)
{
	poll_wait(filp, &aux_wait, wait);

	/* Replies never block */
	if (has_queued_requests())
		return EPOLLIN | EPOLLRDNORM | EPOLLOUT | EPOLLWRNORM;
	return EPOLLOUT | EPOLLWRNORM;
}
