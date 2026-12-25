#ifndef GEOM_H
#define GEOM_H
#include <stdint.h>

#define GEOM_VERSION 3
#define GEOM_MAX_POINTS 64

typedef enum { SHAPE_POINT = 0, SHAPE_LINE = 1, SHAPE_POLYGON = 2 } ShapeKind;

typedef struct {
    double x;
    double y;
} Point;

typedef struct {
    int32_t count;
    Point points[64];
} Polygon;

double polygon_area(const Polygon *p);
double polygon_perimeter(const Polygon *p);
int32_t polygon_add(Polygon *p, double x, double y);
#endif
