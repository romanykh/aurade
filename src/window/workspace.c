#include "workspace.h"
#include "xdg_shell.h"
#include "../shell/mission_control.h"
#include "../shell/dock.h"
#include "../shell/topbar.h"
#include "../shell/widgets.h"
#include "../shell/wallpaper.h"
#include "../shell/desktop_icons.h"
#include <math.h>

void server_init_workspaces(aurade_server_t *server) {
    server->current_workspace = 0;
    server->workspace_offset = 0.0;
    server->workspace_animating = false;
    server->num_workspaces = server->config.num_workspaces > 0 ?
                             server->config.num_workspaces : DEFAULT_WORKSPACES;
    if (server->num_workspaces < 1) server->num_workspaces = 1;
    if (server->num_workspaces > MAX_WORKSPACES) server->num_workspaces = MAX_WORKSPACES;

    for (int i = 0; i < MAX_WORKSPACES; i++) {
        server->workspace_trees[i] = wlr_scene_tree_create(&server->scene->tree);
        wlr_scene_node_set_enabled(&server->workspace_trees[i]->node, i < server->num_workspaces);
    }
    server_update_workspace_positions(server);
}

void server_set_num_workspaces(aurade_server_t *server, int count) {
    if (count < 1) count = 1;
    if (count > MAX_WORKSPACES) count = MAX_WORKSPACES;
    if (server->num_workspaces == count) return;

    int old_count = server->num_workspaces;
    server->num_workspaces = count;
    if (server->config.num_workspaces != count) {
        server->config.num_workspaces = count;
        config_save(&server->config, NULL);
    }

    // If workspaces were reduced, move windows from deleted workspaces to the last available workspace
    if (count < old_count) {
        int dest_ws = count - 1;
        aurade_view_t *view;
        wl_list_for_each(view, &server->views, link) {
            if (view->workspace >= count) {
                view->workspace = dest_ws;
                if (view->scene_tree && server->workspace_trees[dest_ws]) {
                    wlr_scene_node_reparent(&view->scene_tree->node,
                                            server->workspace_trees[dest_ws]);
                }
            }
        }
        if (server->current_workspace >= count) {
            server->current_workspace = dest_ws;
            server->workspace_offset = 0.0;
            server->workspace_animating = false;
            server_workspace_auto_focus(server);
        }
        for (int i = count; i < old_count; i++) {
            if (server->workspace_trees[i]) {
                wlr_scene_node_set_enabled(&server->workspace_trees[i]->node, false);
            }
        }
    } else {
        // Workspaces were added
        for (int i = old_count; i < count; i++) {
            if (!server->workspace_trees[i]) {
                server->workspace_trees[i] = wlr_scene_tree_create(&server->scene->tree);
            }
        }
    }

    server_update_workspace_positions(server);
    if (server->dock) dock_update_visibility(server->dock);
}

void server_delete_workspace(aurade_server_t *server, int ws_to_delete) {
    if (!server || server->num_workspaces <= 1) return;
    if (ws_to_delete < 0 || ws_to_delete >= server->num_workspaces) return;

    int old_count = server->num_workspaces;
    int target_ws = (ws_to_delete > 0) ? (ws_to_delete - 1) : 0;

    // Move views from the deleted workspace to target_ws
    aurade_view_t *view;
    wl_list_for_each(view, &server->views, link) {
        if (view->workspace == ws_to_delete) {
            view->workspace = target_ws;
            if (view->scene_tree && server->workspace_trees[target_ws]) {
                wlr_scene_node_reparent(&view->scene_tree->node,
                                        server->workspace_trees[target_ws]);
            }
        } else if (view->workspace > ws_to_delete) {
            // Shift down workspace index
            view->workspace--;
            if (view->scene_tree && server->workspace_trees[view->workspace]) {
                wlr_scene_node_reparent(&view->scene_tree->node,
                                        server->workspace_trees[view->workspace]);
            }
        }
    }

    // Adjust current workspace if needed
    if (server->current_workspace == ws_to_delete) {
        server->current_workspace = target_ws;
    } else if (server->current_workspace > ws_to_delete) {
        server->current_workspace--;
    }

    server->workspace_offset = 0.0;
    server->workspace_animating = false;

    server->num_workspaces = old_count - 1;
    server->config.num_workspaces = server->num_workspaces;
    config_save(&server->config, NULL);
    if (server->workspace_trees[old_count - 1]) {
        wlr_scene_node_set_enabled(&server->workspace_trees[old_count - 1]->node, false);
    }

    if (server->config.tiling_enabled) {
        for (int w = 0; w < server->num_workspaces; w++) {
            workspace_relayout_tiling(server, w);
        }
    }

    server_update_workspace_positions(server);
    if (server->dock) dock_update_visibility(server->dock);
}

void server_reorder_workspace(aurade_server_t *server, int from_ws, int to_ws) {
    if (!server || server->num_workspaces <= 1) return;
    if (from_ws < 0 || from_ws >= server->num_workspaces) return;
    if (to_ws < 0 || to_ws >= server->num_workspaces) return;
    if (from_ws == to_ws) return;

    aurade_view_t *view;
    wl_list_for_each(view, &server->views, link) {
        if (from_ws < to_ws) {
            if (view->workspace == from_ws) {
                view->workspace = to_ws;
            } else if (view->workspace > from_ws && view->workspace <= to_ws) {
                view->workspace--;
            }
        } else {
            if (view->workspace == from_ws) {
                view->workspace = to_ws;
            } else if (view->workspace >= to_ws && view->workspace < from_ws) {
                view->workspace++;
            }
        }
        if (view->scene_tree && server->workspace_trees[view->workspace]) {
            wlr_scene_node_reparent(&view->scene_tree->node,
                                    server->workspace_trees[view->workspace]);
        }
    }

    if (from_ws < to_ws) {
        if (server->current_workspace == from_ws) {
            server->current_workspace = to_ws;
        } else if (server->current_workspace > from_ws && server->current_workspace <= to_ws) {
            server->current_workspace--;
        }
    } else {
        if (server->current_workspace == from_ws) {
            server->current_workspace = to_ws;
        } else if (server->current_workspace >= to_ws && server->current_workspace < from_ws) {
            server->current_workspace++;
        }
    }

    server->workspace_offset = 0.0;
    server->workspace_animating = false;

    if (server->config.tiling_enabled) {
        int min_ws = from_ws < to_ws ? from_ws : to_ws;
        int max_ws = from_ws > to_ws ? from_ws : to_ws;
        for (int w = min_ws; w <= max_ws; w++) {
            workspace_relayout_tiling(server, w);
        }
    }

    server_update_workspace_positions(server);
    if (server->dock) dock_update_visibility(server->dock);
}

void server_update_workspace_positions(aurade_server_t *server) {
    int screen_w = server->screen_width > 0 ? server->screen_width : 1920;
    int num_ws = server->num_workspaces > 0 ? server->num_workspaces : DEFAULT_WORKSPACES;

    int wp_x1 = 0, wp_x2 = 0;
    bool wp_has_second = false;
    int wp_found = 0;
    bool swiping = (fabs(server->workspace_offset) >= 0.5);

    for (int i = 0; i < MAX_WORKSPACES; i++) {
        if (i >= num_ws) {
            if (server->workspace_trees[i]) {
                wlr_scene_node_set_enabled(&server->workspace_trees[i]->node, false);
            }
            continue;
        }
        int diff = i - server->current_workspace;
        double pos_x = (diff * screen_w) + server->workspace_offset;
        int ipx = (int)round(pos_x);

        wlr_scene_node_set_position(&server->workspace_trees[i]->node, ipx, 0);
        // Only enable a workspace tree if its [0, screen_w] zone actually overlaps [0, screen_w] on screen
        bool visible = !swiping
                       ? (i == server->current_workspace)
                       : (abs(ipx) < screen_w);
        wlr_scene_node_set_enabled(&server->workspace_trees[i]->node, visible);

        if (swiping && visible) {
            if (wp_found == 0) {
                wp_x1 = ipx;
                wp_found = 1;
            } else if (wp_found == 1) {
                wp_x2 = ipx;
                wp_has_second = true;
                wp_found = 2;
            }
        }
    }

    if (swiping && wp_found == 0) {
        wp_x1 = (int)round(server->workspace_offset);
    }
    if (server->wallpaper) {
        wallpaper_set_swipe_offset(server->wallpaper, wp_x1, wp_has_second, wp_x2);
    }
    if (server->desktop_icons) {
        desktop_icons_set_swipe_offset(server->desktop_icons, wp_x1, wp_has_second, wp_x2);
    }
    if (server->widgets) {
        widgets_set_swipe_offset(server->widgets, wp_x1, wp_has_second, wp_x2);
    }

    int center_ws = (int)llround((double)server->current_workspace -
                                 server->workspace_offset / (double)screen_w);
    if (server->views.next && server->views.prev) {
        aurade_view_t *view;
        wl_list_for_each(view, &server->views, link) {
            if (view->minimized) continue;
            bool ws_visible = (view->workspace >= 0 && view->workspace < num_ws &&
                               server->workspace_trees[view->workspace] &&
                               server->workspace_trees[view->workspace]->node.enabled);
            bool is_near = (abs(view->workspace - center_ws) <= 1 ||
                            abs(view->workspace - server->current_workspace) <= 1);
            if (ws_visible || is_near) {
                view_update_workspace_clip(view);
            } else if ((view->blur_node && view->blur_node->node.enabled) ||
                       (view->settings_sidebar_blur && view->settings_sidebar_blur->node.enabled) ||
                       (view->settings_content_blur && view->settings_content_blur->node.enabled)) {
                view_update_blur(view);
            }
        }
    }
}

void server_workspace_auto_focus(aurade_server_t *server) {
    if (!server) return;
    if (!server->config.workspace_auto_focus) return;

    aurade_view_t *view;
    aurade_view_t *candidate = NULL;
    wl_list_for_each(view, &server->views, link) {
        if (!view->minimized &&
            view->anim_type != VIEW_ANIM_MINIMIZE &&
            view->anim_type != VIEW_ANIM_CLOSE &&
            view->workspace == server->current_workspace) {
            candidate = view;
            break;
        }
    }

    if (candidate) {
        view_focus(candidate);
        wlr_seat_pointer_clear_focus(server->seat);
    } else {
        view_unfocus(server);
    }
}

void server_switch_workspace(aurade_server_t *server, int target_workspace, bool animate) {
    if (!server) return;
    server_dismiss_popups(server);
    int num_ws = server->num_workspaces > 0 ? server->num_workspaces : DEFAULT_WORKSPACES;
    if (target_workspace < 0) target_workspace = 0;
    if (target_workspace >= num_ws) target_workspace = num_ws - 1;
    if (target_workspace == server->current_workspace && !animate) return;

    int old_ws = server->current_workspace;
    if (old_ws != target_workspace && server->widgets) {
        widgets_unfocus(server->widgets);
    }

    if (!animate) {
        server->current_workspace = target_workspace;
        server->workspace_offset = 0.0;
        server->workspace_animating = false;
        server_update_workspace_positions(server);
        if (server->dock) {
            dock_update_visibility(server->dock);
        }
        if (server->topbar) {
            topbar_update_visibility(server->topbar);
        }
        schedule_all_outputs(server);
        if (old_ws != target_workspace) {
            server_workspace_auto_focus(server);
        }
        return;
    }

    int screen_w = server->screen_width > 0 ? server->screen_width : 1920;
    int diff = target_workspace - server->current_workspace;
    double cur_offset = server->workspace_offset + (diff * screen_w);

    server->current_workspace = target_workspace;
    server->workspace_offset = cur_offset;

    spring_config_t ws_cfg = server->config.spring;
    ws_cfg.position_threshold = 0.5;
    ws_cfg.velocity_threshold = 1.0;
    spring_simulation_start(&server->workspace_spring, &ws_cfg,
                            cur_offset, 0.0, 0.0);
    server->workspace_animating = true;
    if (server->views.next && server->views.prev) {
        aurade_view_t *view_it;
        wl_list_for_each(view_it, &server->views, link) {
            view_update_blur(view_it);
        }
    }
    server_update_workspace_positions(server);
    if (server->dock) {
        dock_update_visibility(server->dock);
    }
    if (server->topbar) {
        topbar_update_visibility(server->topbar);
    }
    schedule_all_outputs(server);
    if (old_ws != target_workspace) {
        server_workspace_auto_focus(server);
    }
}

void server_step_workspace_spring(aurade_server_t *server, double dt) {
    if (!server->workspace_animating) return;

    bool still_animating = spring_simulation_step(&server->workspace_spring, dt);
    server->workspace_offset = server->workspace_spring.current_pos;

    if (!still_animating) {
        server->workspace_animating = false;
        server->workspace_offset = 0.0;
        server_update_blur_config(server);
    }

    server_update_workspace_positions(server);
}
