/* Public domain. */
#include <linux/interval_tree.h>

/* The imported nodes have no subtree maxima. Stop at the first later start. */
struct interval_tree_node *
interval_tree_iter_first(struct rb_root_cached *root, unsigned long start,
    unsigned long last)
{
	struct rb_node *rb;
	struct interval_tree_node *node;

	for (rb = rb_first_cached(root); rb; rb = rb_next(rb)) {
		node = rb_entry(rb, struct interval_tree_node, rb);
		if (node->start > last)
			break;
		if (node->last >= start)
			return node;
	}
	return NULL;
}

void
interval_tree_insert(struct interval_tree_node *node, struct rb_root_cached *root)
{
	struct rb_node **link = &root->rb_root.rb_node;
	struct rb_node *parent = NULL;

	while (*link) {
		parent = *link;
		if (node->start < rb_entry(parent, struct interval_tree_node, rb)->start)
			link = &parent->rb_left;
		else
			link = &parent->rb_right;
	}
	rb_link_node(&node->rb, parent, link);
	rb_insert_color_cached(&node->rb, root, false);
}

void
interval_tree_remove(struct interval_tree_node *node, struct rb_root_cached *root)
{
	rb_erase_cached(&node->rb, root);
}
