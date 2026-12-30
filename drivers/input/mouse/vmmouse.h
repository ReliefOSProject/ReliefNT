/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _VMMOUSE_H
#define _VMMOUSE_H
struct psmouse;
int vmmouse_detect(struct psmouse *psmouse, bool set_properties);
int vmmouse_init(struct psmouse *psmouse);
#endif
