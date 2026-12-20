/*-
 * Copyright (c) 2023-2025 Bjoern A. Zeeb
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#ifndef	_LINUXKPI_NET_NETMEM_H
#define	_LINUXKPI_NET_NETMEM_H

struct page_pool;

struct netmem_desc {
	struct page_pool	*pp;
};

/* The first field of a LinuxKPI page is vm_page, not pp. */
#define	pp_page_to_nmdesc(_p)						\
    (_Generic((_p),							\
	const struct page *:	(const struct netmem_desc *)&(_p)->pp,	\
	struct page *:		__DECONST(struct netmem_desc *, &(_p)->pp)))

#endif	/* _LINUXKPI_NET_NETMEM_H */
