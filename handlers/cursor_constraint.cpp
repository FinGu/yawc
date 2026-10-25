#include <tuple>

#include "../utils.hpp"
#include "../window_ops.hpp"
#include "../wm_defs.hpp"

void check_constraint_region(struct yawc_server *server){
	struct wlr_pointer_constraint_v1 *constraint = server->active_constraint;
	pixman_region32_t *region = &constraint->region;

	auto toplevel = utils::get_toplevel_from_wlr_surface(constraint->surface);	

	if (server->active_confine_requires_warp && toplevel) {
		server->active_confine_requires_warp = false;

		int gx, gy;
		struct wlr_scene_tree *tree = toplevel->scene_tree;
   		wlr_scene_node_coords(&tree->node, &gx, &gy);

		double lx = server->cursor->x - gx;
		double ly = server->cursor->y - gy;

		if (!pixman_region32_contains_point(region,
				floor(lx), floor(ly), NULL)) {
			int nboxes;
			pixman_box32_t *boxes = pixman_region32_rectangles(region, &nboxes);
			if (nboxes > 0) {
				double sx = (boxes[0].x1 + boxes[0].x2) / 2.;
				double sy = (boxes[0].y1 + boxes[0].y2) / 2.;

				wlr_cursor_warp_closest(server->cursor, NULL,
					sx + gx,
					sy + gy);

				struct timespec now;
				clock_gettime(CLOCK_MONOTONIC, &now);
				auto time = now.tv_sec * 1000 + now.tv_nsec / 1000000;

				wlr_seat_pointer_notify_enter(server->seat, constraint->surface, sx, sy);
				wlr_seat_pointer_notify_motion(server->seat, time, sx, sy);
				wlr_seat_pointer_notify_frame(server->seat);
			}
		}
	}

	// A locked pointer will result in an empty region, thus disallowing all movement
	// ^ we used to have that directly in the pointer motion, i'm not sure it's 100% correct so we're moving it here
	if (constraint->type == WLR_POINTER_CONSTRAINT_V1_CONFINED || constraint->type == WLR_POINTER_CONSTRAINT_V1_LOCKED) {
		pixman_region32_copy(&server->cursor_confine, region);
	} else {
		pixman_region32_clear(&server->cursor_confine);
	}
}

void warp_to_constraint_cursor_hint(struct yawc_server *server) {
	struct wlr_pointer_constraint_v1 *constraint = server->active_constraint;

	if(!constraint->current.cursor_hint.enabled){
		return;
	}

	double sx = constraint->current.cursor_hint.x;
	double sy = constraint->current.cursor_hint.y;

	struct yawc_toplevel *toplevel = utils::get_toplevel_from_wlr_surface(constraint->surface);
	if (!toplevel) {
		return;
	}

	int gx, gy;
	struct wlr_scene_tree *tree = toplevel->scene_tree;
   	wlr_scene_node_coords(&tree->node, &gx, &gy);

	double lx = sx + gx;
	double ly = sy + gy;

	wlr_cursor_warp(server->cursor, NULL, lx, ly);

	// Warp the pointer as well, so that on the next pointer rebase we don't
	// send an unexpected synthetic motion event to clients.
	wlr_seat_pointer_warp(constraint->seat, sx, sy);
}

void handle_pointer_constraint_set_region(struct wl_listener *listener, void *data){
	struct yawc_pointer_constraint* constraint = wl_container_of(listener, constraint, set_region);

	constraint->server->active_confine_requires_warp = true;
}

void handle_pointer_constraint_commit(struct wl_listener *listener, void *data){
	struct yawc_server *sv = wl_container_of(listener, sv, pointer_constraint_commit_list);
	check_constraint_region(sv);
}

void handle_pointer_constraint_destroy(struct wl_listener *listener, void *data){
    struct yawc_pointer_constraint* constraint = wl_container_of(listener, constraint, destroy);

	struct wlr_pointer_constraint_v1 *wlr_constraint = constraint->wlr_constraint;
	struct yawc_server *server = constraint->server;

	wl_list_remove(&constraint->set_region.link);
	wl_list_remove(&constraint->destroy.link);

	if (server->active_constraint == wlr_constraint) {
		warp_to_constraint_cursor_hint(server);

		if (server->pointer_constraint_commit_list.link.next != NULL) {
			wl_list_remove(&server->pointer_constraint_commit_list.link);
		}

		wl_list_init(&server->pointer_constraint_commit_list.link);

		server->active_constraint = nullptr;
	}

	delete constraint;
}

void yawc_server::constrain_cursor(struct wlr_pointer_constraint_v1 *constraint){
    if(this->active_constraint == constraint){
        return;
    }

	wl_list_remove(&this->pointer_constraint_commit_list.link);
	if (this->active_constraint) {
		if(constraint == nullptr){
			warp_to_constraint_cursor_hint(this);
		}

		wlr_pointer_constraint_v1_send_deactivated(
			this->active_constraint);
	}

	this->active_constraint = constraint;

	if (constraint == nullptr) {
		wl_list_init(&this->pointer_constraint_commit_list.link);
		return;
	}

	this->active_confine_requires_warp = true;

	//same bs from sway
	if (pixman_region32_not_empty(&constraint->current.region)) {
		pixman_region32_intersect(&constraint->region,
			&constraint->surface->input_region, &constraint->current.region);
	} else {
		pixman_region32_copy(&constraint->region,
			&constraint->surface->input_region);
	}

	check_constraint_region(this);

	wlr_pointer_constraint_v1_send_activated(constraint);

	this->pointer_constraint_commit_list.notify = handle_pointer_constraint_commit;
	wl_signal_add(&constraint->surface->events.commit,
		&this->pointer_constraint_commit_list);
}

void handle_new_pointer_constraint(struct wl_listener *listener, void *data){
    struct yawc_server* server = wl_container_of(listener, server, new_pointer_constraint);
	struct wlr_pointer_constraint_v1 *tmp_constraint = reinterpret_cast<struct wlr_pointer_constraint_v1*>(data);

    struct wlr_surface *focus = server->seat->pointer_state.focused_surface;

	struct yawc_pointer_constraint *constraint = new yawc_pointer_constraint{};
	constraint->wlr_constraint = tmp_constraint;
	constraint->server = server;

	constraint->set_region.notify = handle_pointer_constraint_set_region;
	wl_signal_add(&tmp_constraint->events.set_region, &constraint->set_region);

	constraint->destroy.notify = handle_pointer_constraint_destroy;
	wl_signal_add(&tmp_constraint->events.destroy, &constraint->destroy);
	
    if (focus && focus == tmp_constraint->surface){
        server->constrain_cursor(tmp_constraint);
    } 
}

void destroy_pointer_constraint_manager(struct wl_listener *listener, void *data){
    struct yawc_server *server = wl_container_of(listener, server, pointer_constraint_manager_destroy);

    wl_list_remove(&server->new_pointer_constraint.link); 
    wl_list_remove(&server->pointer_constraint_manager_destroy.link); 

	pixman_region32_fini(&server->cursor_confine);
}

void yawc_server::create_pointer_constraint(){
	this->active_constraint = nullptr;

	this->active_confine_requires_warp = false;
	pixman_region32_init(&this->cursor_confine);

	wl_list_init(&this->pointer_constraint_commit_list.link);

    this->pointer_constraints = wlr_pointer_constraints_v1_create(this->wl_display);

    this->new_pointer_constraint.notify = &handle_new_pointer_constraint;
    wl_signal_add(&this->pointer_constraints->events.new_constraint, &this->new_pointer_constraint);

    this->pointer_constraint_manager_destroy.notify = &destroy_pointer_constraint_manager;
    wl_signal_add(&this->pointer_constraints->events.destroy, &this->pointer_constraint_manager_destroy);
}

//true for success
bool yawc_server::handle_pointer_motion_constraint(wlr_input_device *input_device, double &dx, double &dy){
    if(!this->active_constraint || input_device->type != WLR_INPUT_DEVICE_POINTER){
        return true;
    }

    auto [node, input] = utils::desktop_node_at(this, this->cursor->x, this->cursor->y);

	struct wlr_surface *surface = utils::get_surface_from_node(node);

	if (this->active_constraint->surface != surface) {
		return false;
	}
    
    double sx = input.x;
    double sy = input.y;

	double sx_confined, sy_confined;
	if (!wlr_region_confine(&this->cursor_confine, sx, sy, sx + dx, sy + dy,
			&sx_confined, &sy_confined)) {
		return false;
	}

	dx = sx_confined - sx;
	dy = sy_confined - sy;

	return true;
}
