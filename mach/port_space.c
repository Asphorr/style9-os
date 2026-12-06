/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The Hobby OS Project
 * All rights reserved.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "kmem.h"
#include "kprintf.h"
#include "panic.h"
#include "port.h"
#include "port_internal.h"
#include "spinlock.h"

/*
 * Port spaces: the per-task table from integer names to rights.  Names
 * are local to a space.  Space lifecycle, name allocation, lookup and
 * drop, and the public space-level calls (port_allocate, port_set_*,
 * port_space_inject_send, ...).  The space_* helpers the message path
 * uses are exported through port_internal.h.
 */

static int	request_notification_held(struct port *source,
		    struct port *notify_port, uint32_t notify_type,
		    uint32_t notify_msgid);

/* ---- space lifecycle ------------------------------------------------ */

struct port_space *
port_space_new(void)
{
	struct port_space	*ps;

	ps = kmalloc(sizeof(*ps));
	if (ps == NULL)
		return (NULL);

	spin_init(&ps->ps_lock, "port-space");
	ps->ps_table = (struct port_entry *)kcalloc(INITIAL_SPACE_CAP,
	    sizeof(struct port_entry));
	if (ps->ps_table == NULL) {
		kfree(ps);
		return (NULL);
	}
	ps->ps_capacity = INITIAL_SPACE_CAP;
	ps->ps_inuse    = 0;
	ps->ps_hint     = 1;	/* skip MACH_PORT_NULL */

	spin_lock(&port_global_lock);
	ps->ps_id = next_space_id++;
	spin_unlock(&port_global_lock);

	return (ps);
}

void
port_space_destroy(struct port_space *ps)
{
	size_t	i;

	if (ps == NULL)
		return;

	spin_lock(&ps->ps_lock);
	for (i = 1; i < ps->ps_capacity; i++) {
		struct port	*p   = ps->ps_table[i].pe_port;
		struct port_set	*set = ps->ps_table[i].pe_set;
		uint8_t		 r   = ps->ps_table[i].pe_rights;

		if (p == NULL && set == NULL)
			continue;

		ps->ps_table[i].pe_port   = NULL;
		ps->ps_table[i].pe_set    = NULL;
		ps->ps_table[i].pe_rights = 0;
		spin_unlock(&ps->ps_lock);
		/* Send-once right torn down unused -> notify its target. */
		if (p != NULL && (r & MACH_PORT_RIGHT_SEND_ONCE) != 0)
			(void)port_notify_enqueue(p,
			    MACH_NOTIFY_SEND_ONCE, 0);
		if (p != NULL)
			port_deref(p, r);
		if (set != NULL)
			port_set_deref(set);
		spin_lock(&ps->ps_lock);
	}
	spin_unlock(&ps->ps_lock);

	kfree(ps->ps_table);
	kfree(ps);
}

static int
space_grow_locked(struct port_space *ps, size_t new_capacity)
{
	struct port_entry	*new_tab;
	size_t			 i;

	new_tab = (struct port_entry *)kcalloc(new_capacity,
	    sizeof(struct port_entry));
	if (new_tab == NULL)
		return (-1);

	for (i = 0; i < ps->ps_capacity && i < new_capacity; i++)
		new_tab[i] = ps->ps_table[i];

	kfree(ps->ps_table);
	ps->ps_table    = new_tab;
	ps->ps_capacity = new_capacity;
	return (0);
}

/*
 * Find a free slot for space_install / space_install_set, growing the
 * table once if needed; dead names stay occupied.  The caller holds
 * ps_lock throughout and fills the slot in.
 */
static int
space_alloc_slot_locked(struct port_space *ps, mach_port_name_t *name_out)
{
	mach_port_name_t	n;
	size_t			i, start;
	bool			grew = false;

retry:
	start = ps->ps_hint == 0 ? 1 : ps->ps_hint;
	for (i = start; i < ps->ps_capacity; i++) {
		if (ps->ps_table[i].pe_port == NULL &&
		    ps->ps_table[i].pe_set == NULL &&
		    !ps->ps_table[i].pe_dead) {
			n = (mach_port_name_t)i;
			goto found;
		}
	}
	for (i = 1; i < start && i < ps->ps_capacity; i++) {
		if (ps->ps_table[i].pe_port == NULL &&
		    ps->ps_table[i].pe_set == NULL &&
		    !ps->ps_table[i].pe_dead) {
			n = (mach_port_name_t)i;
			goto found;
		}
	}

	if (grew)
		return (MACH_E_NOSPACE);
	if (space_grow_locked(ps, ps->ps_capacity * 2) != 0)
		return (MACH_E_NOMEM);
	grew = true;
	goto retry;

found:
	ps->ps_inuse++;
	ps->ps_hint = (n + 1 < ps->ps_capacity) ? (n + 1) : 1;
	*name_out = n;
	return (MACH_MSG_OK);
}

int
space_install(struct port_space *ps, struct port *p, uint8_t rights,
    mach_port_name_t *name_out)
{
	mach_port_name_t	n;
	int			rv;

	if (rights == 0 || p == NULL)
		return (MACH_E_INVAL);

	spin_lock(&ps->ps_lock);
	rv = space_alloc_slot_locked(ps, &n);
	if (rv != MACH_MSG_OK) {
		spin_unlock(&ps->ps_lock);
		return (rv);
	}
	ps->ps_table[n].pe_port   = p;
	ps->ps_table[n].pe_set    = NULL;
	ps->ps_table[n].pe_rights = rights;
	/*
	 * Before the lock drops, so the entry never names the port without
	 * the ref: a deallocate or a lookup's hold could otherwise meet it.
	 */
	port_ref(p, rights);
	spin_unlock(&ps->ps_lock);

	*name_out = n;
	return (MACH_MSG_OK);
}

static int
space_install_set(struct port_space *ps, struct port_set *set,
    mach_port_name_t *name_out)
{
	mach_port_name_t	n;
	int			rv;

	if (set == NULL)
		return (MACH_E_INVAL);

	spin_lock(&ps->ps_lock);
	rv = space_alloc_slot_locked(ps, &n);
	if (rv != MACH_MSG_OK) {
		spin_unlock(&ps->ps_lock);
		return (rv);
	}
	ps->ps_table[n].pe_port   = NULL;
	ps->ps_table[n].pe_set    = set;
	ps->ps_table[n].pe_rights = MACH_PORT_RIGHT_PORT_SET;
	/* Before the lock drops: a lookup's hold must not find it at 0. */
	port_set_ref(set);
	spin_unlock(&ps->ps_lock);

	*name_out = n;
	return (MACH_MSG_OK);
}

struct port *
space_lookup(struct port_space *ps, mach_port_name_t name,
    uint8_t need_right, uint8_t *rights_out)
{
	struct port	*p;
	uint8_t		 r;

	if (name == MACH_PORT_NULL || name == MACH_PORT_DEAD)
		return (NULL);

	spin_lock(&ps->ps_lock);
	if (name >= ps->ps_capacity) {
		spin_unlock(&ps->ps_lock);
		return (NULL);
	}
	p = ps->ps_table[name].pe_port;
	r = ps->ps_table[name].pe_rights;
	if (p == NULL) {
		spin_unlock(&ps->ps_lock);
		return (NULL);
	}
	if ((r & need_right) != need_right) {
		spin_unlock(&ps->ps_lock);
		return (NULL);
	}
	/* Before ps_lock drops: the entry's ref keeps `p' until then. */
	port_hold(p);
	spin_unlock(&ps->ps_lock);

	if (rights_out != NULL)
		*rights_out = r;
	return (p);
}

bool
space_denotes(struct port_space *ps, mach_port_name_t name,
    uint8_t need_right, const struct port *p)
{
	bool	yes;

	if (name == MACH_PORT_NULL || name == MACH_PORT_DEAD)
		return (false);

	spin_lock(&ps->ps_lock);
	yes = name < ps->ps_capacity && ps->ps_table[name].pe_port == p &&
	    (ps->ps_table[name].pe_rights & need_right) == need_right;
	spin_unlock(&ps->ps_lock);
	return (yes);
}

struct port_set *
space_lookup_set(struct port_space *ps, mach_port_name_t name)
{
	struct port_set	*set;

	if (name == MACH_PORT_NULL || name == MACH_PORT_DEAD)
		return (NULL);

	spin_lock(&ps->ps_lock);
	if (name >= ps->ps_capacity) {
		spin_unlock(&ps->ps_lock);
		return (NULL);
	}
	set = ps->ps_table[name].pe_set;
	if (set != NULL)
		port_set_hold(set);
	spin_unlock(&ps->ps_lock);
	return (set);
}

/*
 * Is `name` a dead name?  Lets the send path answer MACH_E_DEAD rather
 * than MACH_E_RIGHT for a name mach_port_type has already converted.
 */
bool
space_name_is_dead(struct port_space *ps, mach_port_name_t name)
{
	bool	dead;

	if (ps == NULL || name == MACH_PORT_NULL || name == MACH_PORT_DEAD)
		return (false);

	spin_lock(&ps->ps_lock);
	dead = (name < ps->ps_capacity && ps->ps_table[name].pe_dead != 0);
	spin_unlock(&ps->ps_lock);
	return (dead);
}

uint32_t
mach_port_type(struct port_space *ps, mach_port_name_t name)
{
	struct port	*p;
	uint8_t		 r;
	bool		 dead;

	if (ps == NULL || name == MACH_PORT_NULL || name == MACH_PORT_DEAD)
		return (0);

	spin_lock(&ps->ps_lock);
	if (name >= ps->ps_capacity) {
		spin_unlock(&ps->ps_lock);
		return (0);
	}
	if (ps->ps_table[name].pe_dead) {
		spin_unlock(&ps->ps_lock);
		return (MACH_PORT_TYPE_DEAD_NAME);
	}
	p = ps->ps_table[name].pe_port;
	r = ps->ps_table[name].pe_rights;
	if (p == NULL && ps->ps_table[name].pe_set == NULL) {
		spin_unlock(&ps->ps_lock);
		return (0);
	}

	/*
	 * A set, or a name holding RECEIVE, is reported by its rights
	 * whatever p_dead says: the receiver defines the port's life (and
	 * the no-senders fallback sets p_dead with RECEIVE still held).
	 * Only a SEND / SEND_ONCE name can become a dead name.
	 */
	if (ps->ps_table[name].pe_set != NULL ||
	    (r & MACH_PORT_RIGHT_RECEIVE) != 0) {
		spin_unlock(&ps->ps_lock);
		return ((uint32_t)r);
	}

	/*
	 * Lock order ps_lock -> p_lock: nothing takes a space lock while
	 * holding a port lock.  ps_lock pins the entry, and the entry's
	 * ref keeps `p` alive.
	 */
	spin_lock(&p->p_lock);
	dead = p->p_dead;
	spin_unlock(&p->p_lock);

	if (!dead) {
		spin_unlock(&ps->ps_lock);
		return ((uint32_t)r);
	}

	/*
	 * The port died: turn the entry into a dead name, which keeps the
	 * slot until the holder deallocates it, and release the entry's
	 * ref (possibly the last) once ps_lock is dropped.
	 */
	ps->ps_table[name].pe_port   = NULL;
	ps->ps_table[name].pe_set    = NULL;
	ps->ps_table[name].pe_rights = 0;
	ps->ps_table[name].pe_dead   = 1;
	spin_unlock(&ps->ps_lock);

	port_deref(p, r);
	return (MACH_PORT_TYPE_DEAD_NAME);
}

static int
space_drop(struct port_space *ps, mach_port_name_t name)
{
	struct port	*p;
	struct port_set	*set;
	uint8_t		 r;

	if (name == MACH_PORT_NULL || name == MACH_PORT_DEAD)
		return (MACH_E_INVAL);

	spin_lock(&ps->ps_lock);
	if (name >= ps->ps_capacity) {
		spin_unlock(&ps->ps_lock);
		return (MACH_E_NAME);
	}
	/*
	 * A dead name holds no ref (dropped at conversion): just free the
	 * slot.
	 */
	if (ps->ps_table[name].pe_dead) {
		ps->ps_table[name].pe_dead = 0;
		ps->ps_inuse--;
		if (name < ps->ps_hint)
			ps->ps_hint = name;
		spin_unlock(&ps->ps_lock);
		return (MACH_MSG_OK);
	}
	if (ps->ps_table[name].pe_port == NULL &&
	    ps->ps_table[name].pe_set == NULL) {
		spin_unlock(&ps->ps_lock);
		return (MACH_E_NAME);
	}
	p   = ps->ps_table[name].pe_port;
	set = ps->ps_table[name].pe_set;
	r   = ps->ps_table[name].pe_rights;
	ps->ps_table[name].pe_port   = NULL;
	ps->ps_table[name].pe_set    = NULL;
	ps->ps_table[name].pe_rights = 0;
	ps->ps_inuse--;
	if (name < ps->ps_hint)
		ps->ps_hint = name;
	spin_unlock(&ps->ps_lock);

	/*
	 * A send-once right destroyed unused fires MACH_NOTIFY_SEND_ONCE at
	 * its target, unblocking a client waiting for a reply that will
	 * never come.  This is the deallocate path; port_space_destroy does
	 * the same at teardown.  A right consumed by sending goes through
	 * space_drop_one_right instead, so a real reply fires nothing.
	 * Fired before port_deref, while the right's ref keeps `p` alive.
	 */
	if (p != NULL && (r & MACH_PORT_RIGHT_SEND_ONCE) != 0)
		(void)port_notify_enqueue(p, MACH_NOTIFY_SEND_ONCE, 0);

	if (p != NULL)
		port_deref(p, r);
	if (set != NULL)
		port_set_deref(set);
	return (MACH_MSG_OK);
}

/*
 * Drop one right kind from a name, leaving the rest (MOVE_SEND on a
 * name with RECEIVE and SEND keeps the RECEIVE).  An emptied entry is
 * removed.
 */
int
space_drop_one_right(struct port_space *ps, mach_port_name_t name,
    uint8_t right)
{
	struct port	*p;
	bool		 removed = false;

	if (name == MACH_PORT_NULL || name == MACH_PORT_DEAD)
		return (MACH_E_INVAL);

	spin_lock(&ps->ps_lock);
	if (name >= ps->ps_capacity ||
	    ps->ps_table[name].pe_port == NULL ||
	    (ps->ps_table[name].pe_rights & right) == 0) {
		spin_unlock(&ps->ps_lock);
		return (MACH_E_NAME);
	}
	p = ps->ps_table[name].pe_port;
	ps->ps_table[name].pe_rights =
	    (uint8_t)(ps->ps_table[name].pe_rights & ~right);
	if (ps->ps_table[name].pe_rights == 0) {
		ps->ps_table[name].pe_port = NULL;
		ps->ps_inuse--;
		if (name < ps->ps_hint)
			ps->ps_hint = name;
		removed = true;
	}
	spin_unlock(&ps->ps_lock);

	(void)removed;
	port_deref(p, right);
	return (MACH_MSG_OK);
}

/*
 * Remove a right from a name without port_deref: the caller is moving
 * the right elsewhere (MOVE_RECEIVE into an in-flight message).  An
 * emptied entry is freed.  The port's p_has_receive and counts are
 * untouched; the right lives on in whatever now holds it.
 */
int
space_unbind_no_deref(struct port_space *ps, mach_port_name_t name,
    uint8_t right)
{

	if (name == MACH_PORT_NULL || name == MACH_PORT_DEAD)
		return (MACH_E_INVAL);

	spin_lock(&ps->ps_lock);
	if (name >= ps->ps_capacity ||
	    ps->ps_table[name].pe_port == NULL ||
	    (ps->ps_table[name].pe_rights & right) == 0) {
		spin_unlock(&ps->ps_lock);
		return (MACH_E_NAME);
	}
	ps->ps_table[name].pe_rights =
	    (uint8_t)(ps->ps_table[name].pe_rights & ~right);
	if (ps->ps_table[name].pe_rights == 0) {
		ps->ps_table[name].pe_port = NULL;
		ps->ps_inuse--;
		if (name < ps->ps_hint)
			ps->ps_hint = name;
	}
	spin_unlock(&ps->ps_lock);
	return (MACH_MSG_OK);
}

/*
 * Install a port at a new name without port_ref: the caller delivers a
 * right it already owns (the other half of space_unbind_no_deref, or a
 * SEND ref taken for the purpose).
 */
int
space_install_no_ref(struct port_space *ps, struct port *p, uint8_t rights,
    mach_port_name_t *name_out)
{
	mach_port_name_t	n;
	int			rv;

	if (rights == 0 || p == NULL)
		return (MACH_E_INVAL);

	spin_lock(&ps->ps_lock);
	rv = space_alloc_slot_locked(ps, &n);
	if (rv != MACH_MSG_OK) {
		spin_unlock(&ps->ps_lock);
		return (rv);
	}
	ps->ps_table[n].pe_port   = p;
	ps->ps_table[n].pe_set    = NULL;
	ps->ps_table[n].pe_rights = rights;
	spin_unlock(&ps->ps_lock);

	*name_out = n;
	return (MACH_MSG_OK);
}

/* ---- public space-level operations ---------------------------------- */

mach_port_name_t
port_allocate(struct port_space *ps, uint8_t rights)
{
	struct port		*p;
	mach_port_name_t	 n;
	int			 rv;

	if (rights == 0 ||
	    (rights & ~(MACH_PORT_RIGHT_RECEIVE |
	                MACH_PORT_RIGHT_SEND |
	                MACH_PORT_RIGHT_SEND_ONCE)) != 0)
		return (MACH_PORT_NULL);

	p = port_create();
	if (p == NULL)
		return (MACH_PORT_NULL);

	rv = space_install(ps, p, rights, &n);
	if (rv != MACH_MSG_OK) {
		port_free(p);
		return (MACH_PORT_NULL);
	}
	return (n);
}

int
port_deallocate(struct port_space *ps, mach_port_name_t name)
{

	return (space_drop(ps, name));
}

int
port_mod_refs(struct port_space *ps, mach_port_name_t name, uint8_t right)
{

	return (space_drop_one_right(ps, name, right));
}

mach_port_name_t
port_set_allocate(struct port_space *ps)
{
	struct port_set		*set;
	mach_port_name_t	 n;
	int			 rv;

	set = port_set_create();
	if (set == NULL)
		return (MACH_PORT_NULL);

	rv = space_install_set(ps, set, &n);
	if (rv != MACH_MSG_OK) {
		port_set_free(set);
		return (MACH_PORT_NULL);
	}
	return (n);
}

int
port_set_insert(struct port_space *ps, mach_port_name_t set_name,
    mach_port_name_t port_name)
{
	struct port_set	*set;
	struct port	*p;
	uint8_t		 dummy;
	int		 rv;

	set = space_lookup_set(ps, set_name);
	if (set == NULL)
		return (MACH_E_NAME);

	p = space_lookup(ps, port_name, MACH_PORT_RIGHT_RECEIVE, &dummy);
	if (p == NULL) {
		port_set_release(set);
		return (MACH_E_RIGHT);
	}

	/*
	 * Both locks, set first as in the set receive, so neither can die
	 * between the checks and the link: a member of a dead set, or a
	 * dead member, would never be let go.
	 */
	rv = MACH_MSG_OK;
	spin_lock(&set->ps_lock);
	spin_lock(&p->p_lock);
	if (set->ps_dead)
		rv = MACH_E_NAME;
	else if (!p->p_has_receive)
		rv = MACH_E_RIGHT;
	else if (p->p_set != NULL)
		rv = MACH_E_INVAL;	/* port already in a set */
	else {
		p->p_set = set;
		p->p_set_link = set->ps_members_head;
		set->ps_members_head = p;
		set->ps_member_count++;
		set->ps_holds++;	/* the membership's */
	}
	spin_unlock(&p->p_lock);
	spin_unlock(&set->ps_lock);

	port_release(p);
	port_set_release(set);
	return (rv);
}

int
port_space_inject_send(struct port_space *src, mach_port_name_t src_name,
    struct port_space *dst, mach_port_name_t *dst_name_out)
{
	struct port		*p;
	mach_port_name_t	 n;
	uint8_t			 rights;
	int			 rv;

	if (src == NULL || dst == NULL || dst_name_out == NULL)
		return (MACH_E_INVAL);

	/* space_install takes the new entry's SEND ref. */
	p = space_lookup(src, src_name, MACH_PORT_RIGHT_SEND, &rights);
	if (p == NULL)
		return (MACH_E_RIGHT);

	rv = space_install(dst, p, MACH_PORT_RIGHT_SEND, &n);
	port_release(p);
	if (rv != MACH_MSG_OK)
		return (rv);

	*dst_name_out = n;
	return (MACH_MSG_OK);
}

mach_port_name_t
port_set_extract(struct port_space *ps, mach_port_name_t port_name)
{
	struct port_set		*set;
	struct port		*p;
	mach_port_name_t	 result;
	uint8_t			 dummy;
	size_t			 i;

	if (ps == NULL)
		return (MACH_PORT_NULL);

	/*
	 * RECEIVE required, as for insert and remove: set membership is a
	 * receiver's business.
	 */
	p = space_lookup(ps, port_name, MACH_PORT_RIGHT_RECEIVE, &dummy);
	if (p == NULL)
		return (MACH_PORT_NULL);

	/* Only compared below, never followed. */
	spin_lock(&p->p_lock);
	set = p->p_set;
	spin_unlock(&p->p_lock);
	port_release(p);
	if (set == NULL)
		return (MACH_PORT_NULL);

	/*
	 * Map the set back to its name.  port_set_insert looks both up in
	 * one space, so the set is named in `ps`, once.
	 */
	result = MACH_PORT_NULL;
	spin_lock(&ps->ps_lock);
	for (i = 1; i < ps->ps_capacity; i++) {
		if (ps->ps_table[i].pe_set == set) {
			result = (mach_port_name_t)i;
			break;
		}
	}
	spin_unlock(&ps->ps_lock);
	return (result);
}

int
port_set_remove(struct port_space *ps, mach_port_name_t set_name,
    mach_port_name_t port_name)
{
	struct port_set	*set;
	struct port	*p, *cur, *prev;
	uint8_t		 dummy;
	bool		 mine;

	set = space_lookup_set(ps, set_name);
	if (set == NULL)
		return (MACH_E_NAME);

	p = space_lookup(ps, port_name, MACH_PORT_RIGHT_RECEIVE, &dummy);
	if (p == NULL) {
		port_set_release(set);
		return (MACH_E_RIGHT);
	}

	/* The link is the list's; unlinked only if it is still on it. */
	spin_lock(&set->ps_lock);
	prev = NULL;
	for (cur = set->ps_members_head; cur != NULL; cur = cur->p_set_link) {
		if (cur == p) {
			if (prev == NULL)
				set->ps_members_head = cur->p_set_link;
			else
				prev->p_set_link = cur->p_set_link;
			set->ps_member_count--;
			p->p_set_link = NULL;
			break;
		}
		prev = cur;
	}
	spin_unlock(&set->ps_lock);

	/*
	 * Whoever clears p_set drops the membership's hold: here, or the
	 * port's death or the set's, if either got there first.
	 */
	spin_lock(&p->p_lock);
	mine = p->p_set == set;
	if (mine)
		p->p_set = NULL;
	spin_unlock(&p->p_lock);
	if (mine)
		port_set_release(set);

	port_release(p);
	port_set_release(set);
	return (mine ? MACH_MSG_OK : MACH_E_INVAL);
}

int
port_request_notification(struct port_space *space, mach_port_name_t name,
    uint32_t notify_type, mach_port_name_t notify_port_name,
    uint32_t notify_msgid, mach_port_name_t *prev_out)
{
	struct port	*source;
	struct port	*notify_port;
	uint8_t		 required;
	uint8_t		 dummy;
	int		 rv;

	if (space == NULL || prev_out == NULL)
		return (MACH_E_INVAL);

	/*
	 * NO_SENDERS and PORT_DESTROYED are registered by the receiver (all
	 * senders gone; the right about to be destroyed), DEAD_NAME by a
	 * SEND holder (the port died).  SEND_ONCE needs no registration;
	 * other types are not supported.
	 */
	switch (notify_type) {
	case MACH_NOTIFY_NO_SENDERS:
	case MACH_NOTIFY_PORT_DESTROYED:
		required = MACH_PORT_RIGHT_RECEIVE;
		break;
	case MACH_NOTIFY_DEAD_NAME:
		required = MACH_PORT_RIGHT_SEND;
		break;
	default:
		return (MACH_E_INVAL);
	}

	source = space_lookup(space, name, required, &dummy);
	if (source == NULL)
		return (MACH_E_RIGHT);

	notify_port = space_lookup(space, notify_port_name,
	    MACH_PORT_RIGHT_SEND, &dummy);
	if (notify_port == NULL) {
		port_release(source);
		return (MACH_E_RIGHT);
	}

	rv = request_notification_held(source, notify_port, notify_type,
	    notify_msgid);
	port_release(notify_port);
	port_release(source);
	*prev_out = MACH_PORT_NULL;
	return (rv);
}

/*
 * port_request_notification with both ports looked up and held.  The
 * replaced registration is not mapped back to a name; tracking it is the
 * caller's job.
 */
static int
request_notification_held(struct port *source, struct port *notify_port,
    uint32_t notify_type, uint32_t notify_msgid)
{
	struct port	*prev_target;

	/*
	 * A port cannot watch itself: for NO_SENDERS the kernel's SEND ref
	 * would keep a sender alive for ever, a DEAD_NAME notice would go to
	 * the port that just died, and a PORT_DESTROYED right would be queued
	 * on itself, for good.
	 */
	if (source == notify_port)
		return (MACH_E_INVAL);

	/*
	 * DEAD_NAME: allocate a node and take a SEND ref outside p_lock,
	 * and let port_dead_name_link append the watch.  If this target is
	 * already armed it only updates the tag, and the spare node and ref
	 * are ours to release (dup).
	 */
	if (notify_type == MACH_NOTIFY_DEAD_NAME) {
		struct port_notify_node	*node;
		bool			 dup;
		int			 rv;

		node = kmalloc(sizeof(*node));
		if (node == NULL)
			return (MACH_E_NOMEM);
		port_ref(notify_port, MACH_PORT_RIGHT_SEND);
		rv = port_dead_name_link(source, notify_port, node,
		    notify_msgid, &dup);
		if (rv != MACH_MSG_OK || dup) {
			port_deref(notify_port, MACH_PORT_RIGHT_SEND);
			kfree(node);
		}
		return (rv);
	}

	/*
	 * NO_SENDERS and PORT_DESTROYED have one slot each.  The new SEND ref
	 * is taken before the swap, so a concurrent fire finds a live ref;
	 * the replaced registration's ref is dropped after it.  port_deref
	 * releases the new one when it fires or when RECEIVE goes.
	 */
	port_ref(notify_port, MACH_PORT_RIGHT_SEND);

	/*
	 * The receive right may have gone since the lookup, and with it the
	 * slots port_deref clears: a registration set now would never be
	 * released.
	 */
	spin_lock(&source->p_lock);
	if (!source->p_has_receive) {
		spin_unlock(&source->p_lock);
		port_deref(notify_port, MACH_PORT_RIGHT_SEND);
		return (MACH_E_RIGHT);
	}
	if (notify_type == MACH_NOTIFY_NO_SENDERS) {
		prev_target                    = source->p_notify_no_senders;
		source->p_notify_no_senders    = notify_port;
		source->p_notify_no_senders_id = notify_msgid;
	} else {
		prev_target = source->p_notify_port_destroyed;
		source->p_notify_port_destroyed    = notify_port;
		source->p_notify_port_destroyed_id = notify_msgid;
	}
	spin_unlock(&source->p_lock);

	if (prev_target != NULL)
		port_deref(prev_target, MACH_PORT_RIGHT_SEND);
	return (MACH_MSG_OK);
}

/* ---- introspection -------------------------------------------------- */

size_t
port_space_inuse(struct port_space *ps)
{
	size_t	v;

	spin_lock(&ps->ps_lock);
	v = ps->ps_inuse;
	spin_unlock(&ps->ps_lock);
	return (v);
}

size_t
port_queue_len(struct port_space *ps, mach_port_name_t name)
{
	struct port	*p;
	uint8_t		 dummy;
	size_t		 v;

	p = space_lookup(ps, name, 0, &dummy);
	if (p == NULL)
		return (0);
	spin_lock(&p->p_lock);
	v = p->p_qlen;
	spin_unlock(&p->p_lock);
	port_release(p);
	return (v);
}

size_t
port_space_snapshot(struct port_space *ps,
    struct mach_port_snapshot_entry *out, size_t max_entries)
{
	struct port			*p;
	struct port_set			*set;
	struct mach_port_snapshot_entry	*e;
	size_t				 i, n;
	uint8_t				 r;

	if (ps == NULL || out == NULL || max_entries == 0)
		return (0);

	n = 0;
	spin_lock(&ps->ps_lock);
	for (i = 1; i < ps->ps_capacity && n < max_entries; i++) {
		p   = ps->ps_table[i].pe_port;
		set = ps->ps_table[i].pe_set;
		r   = ps->ps_table[i].pe_rights;

		if (p == NULL && set == NULL)
			continue;

		e = &out[n];
		e->mpse_name             = (mach_port_name_t)i;
		e->mpse_rights           = r;
		e->mpse_special          = PORT_SPECIAL_NONE;
		e->mpse_flags            = 0;
		e->mpse_object_id        = 0;
		e->mpse_qlen             = 0;
		e->mpse_qmax             = 0;
		e->mpse_refs             = 0;
		e->mpse_send_count       = 0;
		e->mpse_send_once_count  = 0;
		e->mpse_member_count     = 0;

		if (set != NULL) {
			e->mpse_kind = (uint8_t)PORT_SNAPSHOT_KIND_SET;
			spin_lock(&set->ps_lock);
			e->mpse_object_id    = set->ps_id;
			e->mpse_refs         = set->ps_refs;
			e->mpse_member_count = (uint32_t)set->ps_member_count;
			if (set->ps_dead)
				e->mpse_flags |= PORT_SNAPSHOT_FLAG_DEAD;
			spin_unlock(&set->ps_lock);
		} else {
			e->mpse_kind = (uint8_t)PORT_SNAPSHOT_KIND_PORT;
			spin_lock(&p->p_lock);
			e->mpse_object_id       = p->p_id;
			e->mpse_special         = p->p_special;
			e->mpse_qlen            = (uint32_t)p->p_qlen;
			e->mpse_qmax            = (uint32_t)p->p_qmax;
			e->mpse_refs            = p->p_refs;
			e->mpse_send_count      = p->p_send_count;
			e->mpse_send_once_count = p->p_send_once_count;
			if (p->p_dead)
				e->mpse_flags |= PORT_SNAPSHOT_FLAG_DEAD;
			spin_unlock(&p->p_lock);
		}

		n++;
	}
	spin_unlock(&ps->ps_lock);
	return (n);
}

void
port_space_print(struct port_space *ps)
{
	size_t	i;

	spin_lock(&ps->ps_lock);
	kprintf("port_space id=%llu cap=%zu inuse=%zu:\n",
	    (unsigned long long)ps->ps_id,
	    ps->ps_capacity, ps->ps_inuse);
	for (i = 1; i < ps->ps_capacity; i++) {
		struct port *p = ps->ps_table[i].pe_port;
		struct port_set *set = ps->ps_table[i].pe_set;
		uint8_t r = ps->ps_table[i].pe_rights;

		if (p == NULL && set == NULL)
			continue;

		if (set != NULL) {
			spin_lock(&set->ps_lock);
			kprintf("  name=%-5zu SET id=%llu members=%zu "
			    "refs=%u%s\n",
			    i,
			    (unsigned long long)set->ps_id,
			    set->ps_member_count,
			    set->ps_refs,
			    set->ps_dead ? " DEAD" : "");
			spin_unlock(&set->ps_lock);
			continue;
		}

		spin_lock(&p->p_lock);
		kprintf("  name=%-5zu port_id=%llu rights=%s%s%s "
		    "qlen=%zu/%zu refs=%u send=%u so=%u%s%s\n",
		    i,
		    (unsigned long long)p->p_id,
		    (r & MACH_PORT_RIGHT_RECEIVE)   ? "R" : "-",
		    (r & MACH_PORT_RIGHT_SEND)      ? "S" : "-",
		    (r & MACH_PORT_RIGHT_SEND_ONCE) ? "O" : "-",
		    p->p_qlen, p->p_qmax,
		    p->p_refs, p->p_send_count, p->p_send_once_count,
		    p->p_dead   ? " DEAD"   : "",
		    p->p_set    ? " (set)" : "");
		spin_unlock(&p->p_lock);
	}
	spin_unlock(&ps->ps_lock);
}
