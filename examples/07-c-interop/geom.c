#include "geom.h"
#include <math.h>

double polygon_area(const Polygon *p) {
    double a = 0;
    for (int i = 0; i < p->count; i++) {
        const Point *u = &p->points[i], *v = &p->points[(i + 1) % p->count];
        a += u->x * v->y - v->x * u->y;
    }
    return fabs(a) / 2.0;
}

double polygon_perimeter(const Polygon *p) {
    double s = 0;
    for (int i = 0; i < p->count; i++) {
        const Point *u = &p->points[i], *v = &p->points[(i + 1) % p->count];
        s += hypot(v->x - u->x, v->y - u->y);
    }
    return s;
}

int32_t polygon_add(Polygon *p, double x, double y) {
    if (p->count >= GEOM_MAX_POINTS) return -1;
    p->points[p->count].x = x;
    p->points[p->count].y = y;
    return p->count++;
}
