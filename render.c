#include <u.h>
#include <libc.h>
#include <thread.h>
#include <draw.h>
#include <memdraw.h>
#include <geometry.h>
#include "graphics.h"
#include "internal.h"

#define TILESTKSZ	(32*1024)
#define PROCSTKSZ	(8*1024)

static Point3
defvertexshader(Shaderparams *sp)
{
	sp->v->n = model2world(sp->entity, sp->v->n);
	sp->v->p = model2world(sp->entity, sp->v->p);
	return world2clip(sp->camera, sp->v->p);
}

static Color
defpicselshader(Shaderparams *sp)
{
	return sp->v->c;
}

static Shadertab defstab = {
	.name		= "*default*",
	.vs		= defvertexshader,
	.fs		= defpicselshader
};

static Material defmtl = {
	.name		= "*default*",
	.ambient	= { 1,1,1,1 },
	.diffuse	= { 1,1,1,1 },
	.specular	= { 1,1,1,1 },
	.shininess	= 1,
	.diffusemap	= nil,
	.specularmap	= nil,
	.normalmap	= nil,
	.shaders	= &defstab
};

static Vertexattr *
sparams_getuniform(Shaderparams *sp, char *id)
{
	return _getvattr(&sp->camera->uniforms, id);
}

void
setuniform(Camera *c, char *id, int type, void *val)
{
	_addvattr(&c->uniforms, id, type, val);
}

static Vertexattr *
sparams_getattr(Shaderparams *sp, char *id)
{
	return _getvattr(sp->v, id);
}

static void
sparams_setattr(Shaderparams *sp, char *id, int type, void *val)
{
	_addvattr(sp->v, id, type, val);
}

#define mulalpha1(a, v, tmp)	(tmp=(a)*(v)+128, (tmp+(tmp>>8))>>8)

static ulong
mulalpha(ulong c)
{
	ushort r, g, b, a, t;

	a = c     & 0xff;
	b = c>>8  & 0xff;
	g = c>>16 & 0xff;
	r = c>>24 & 0xff;
	r = mulalpha1(a, r, t);
	g = mulalpha1(a, g, t);
	b = mulalpha1(a, b, t);
	return (r<<24)|(g<<16)|(b<<8)|a;
}

static void
sparams_toraster(Shaderparams *sp, char *rname, void *v)
{
	Framebuf *fb;
	Raster *r;
	ulong c;

	if(v == nil)
		return;

	fb = sp->fb;
	r = fb->fetchraster(fb, rname);
	if(r == nil)
		return;

	switch(r->chan){
	case COLOR32:
		c = mulalpha(col2ul(*(Color*)v));
		_rasterput(r, sp->p, &c);
		break;
	case FLOAT32:
		_rasterput(r, sp->p, v);
		break;
	}
}

static void
pixel(Raster *fb, Point p, Color c, int blend)
{
	Color dc;

	if(blend){
		dc = ul2col(srgb2linearul(getpixel(fb, p)));
		c = lerp3(dc, c, c.a);	/* SoverD */
//		c = addpt3(mulpt3(dc, 1), mulpt3(c, 1-c.a));
//		c = subpt3(Vec3(1,1,1), subpt3(dc, c));
//		c = subpt3(addpt3(dc, c), Vec3(1,1,1));
	}
	putpixel(fb, p, mulalpha(linear2srgbul(col2ul(c))));
}

static int
isvisible(Point3 p)
{
	if(p.x < -p.w || p.x > p.w ||
	   p.y < -p.w || p.y > p.w ||
	   p.z < -p.w || p.z > p.w)
		return 0;
	return 1;
}

static int
isfacingback(BPrimitive *p)
{
	double sa;	/* signed double area */

	sa = p->v[0].p.x * p->v[1].p.y - p->v[0].p.y * p->v[1].p.x +
	     p->v[1].p.x * p->v[2].p.y - p->v[1].p.y * p->v[2].p.x +
	     p->v[2].p.x * p->v[0].p.y - p->v[2].p.y * p->v[0].p.x;
	return sa <= 0;	/* 0 - CCW, 1 - CW */
}

static int
istoporleft(Point2 *e0, Point2 *e1)
{
	Point2 e01;

	e01 = subpt2(*e1, *e0);
	return e01.y > 0			/* left */
		|| (e01.y == 0 && e01.x < 0);	/* top */
}

static void
initAbuf(Framebuf *fb)
{
	if(fb->abuf.stk != nil)
		return;

	fb->abuf.stk = _emalloc(Dx(fb->r)*Dy(fb->r)*sizeof(Astk));
	memset(fb->abuf.stk, 0, Dx(fb->r)*Dy(fb->r)*sizeof(Astk));
}

static void
pushtoAbuf(Framebuf *fb, Point p, Color c, float z)
{
	Abuf *buf;
	Astk *stk;
	int i;

	buf = &fb->abuf;
	stk = &buf->stk[p.y*Dx(fb->r) + p.x];
	if(stk->size == stk->cap){
		stk->cap += 16;
		stk->items = _erealloc(stk->items, stk->cap*sizeof(*stk->items));
		memset(&stk->items[stk->size], 0, 16*sizeof(*stk->items));
	}

	for(i = 0; i < stk->size; i++){
		if(z > stk->items[i].z)
			break;
		/* ignore pixels behind opaque fragments */
		if(stk->items[i].c.a == 1)
			return;
	}

	if(i < stk->size)
		memmove(&stk->items[i+1], &stk->items[i], (stk->size - i)*sizeof(*stk->items));
	stk->items[i] = (Fragment){c, z};

	if(stk->size++ < 1){
		stk->p = p;
		qlock(buf);
		if(buf->nact % 512 == 0)
			buf->act = _erealloc(buf->act, (buf->nact + 512)*sizeof(*buf->act));
		buf->act[buf->nact++] = stk;
		qunlock(buf);
	}
	/* if the new pixel is opaque, ignore all fragments behind it */
	if(c.a == 1)
		stk->size = i+1;
}

static void
squashAbuf(Framebuf *fb, Rectangle *wr, int blend)
{
	Abuf *buf;
	Astk *stk;
	Raster *cr, *zr;
	int x, y, ss;

	buf = &fb->abuf;
	cr = fb->rasters;
	zr = cr->next;
	for(y = wr->min.y; y < wr->max.y; y++)
	for(x = wr->min.x; x < wr->max.x; x++){
		stk = &buf->stk[y*Dx(*wr) + x];
		ss = stk->size;
		if(ss < 1)
			continue;
		while(ss--)
			pixel(cr, stk->p, stk->items[ss].c, blend);
		/* write to the depth buffer as well */
		putdepth(zr, stk->p, stk->items[0].z);
	}
}

static void
rasterizept(Rastertask *task)
{
	Shaderparams *sp;
	Raster *cr, *zr;
	BPrimitive *prim;
	Point p;
	Color c;
	float z;
	uint ropts;

	prim = &task->p;
	sp = task->fsp;

	cr = sp->fb->rasters;
	zr = cr->next;

	ropts = sp->camera->rendopts;

	p = (Point){prim->v[0].p.x, prim->v[0].p.y};

	z = fclamp(prim->v[0].p.z, 0, 1);
	if((ropts & RODepth) && z <= getdepth(zr, p))
		return;

	*sp->v = prim->v[0];
	sp->p = p;
	c = prim->mtl->shaders->fs(sp);
	if(c.a == 0)			/* discard non-colors */
		return;
	if(ropts & RODepth)
		putdepth(zr, p, z);
	if(ropts & ROAbuff)
		pushtoAbuf(sp->fb, p, c, z);
	else
		pixel(cr, p, c, ropts & ROBlend);
}

static void
rasterizeline(Rastertask *task)
{
	Shaderparams *sp;
	Raster *cr, *zr;
	BPrimitive *prim;
	Point p, dp, Δp, p0, p1;
	Color c;
	double dplen, perc;
	float z, pcz;
	uint ropts;
	int steep, Δe, e, Δy;

	prim = &task->p;
	sp = task->fsp;

	cr = sp->fb->rasters;
	zr = cr->next;

	ropts = sp->camera->rendopts;

	p0 = (Point){prim->v[0].p.x, prim->v[0].p.y};
	p1 = (Point){prim->v[1].p.x, prim->v[1].p.y};
	/* clip it against our wr */
	if(!_rectclipline(task->wr, &p0, &p1))
		return;

	_adjustlineverts(&p0, &p1, prim->v+0, prim->v+1);

	steep = 0;
	/* transpose the points */
	if(abs(p0.x-p1.x) < abs(p0.y-p1.y)){
		steep = 1;
		SWAP(int, &p0.x, &p0.y);
		SWAP(int, &p1.x, &p1.y);
	}

	/* make them left-to-right */
	if(p0.x > p1.x){
		SWAP(Point, &p0, &p1);
		SWAP(BVertex, prim->v+0, prim->v+1);
	}

	dp = subpt(p1, p0);
	dplen = hypot(dp.x, dp.y);
	dplen = dplen == 0? 0: 1.0/dplen;
	Δe = 2*abs(dp.y);
	e = 0;
	Δy = p1.y > p0.y? 1: -1;

	for(p = p0; p.x <= p1.x; p.x++){
		Δp = subpt(p, p0);
		perc = dplen*hypot(Δp.x, Δp.y);

		if(steep) SWAP(int, &p.x, &p.y);

		z = flerp(prim->v[0].p.z, prim->v[1].p.z, perc);
		/* TODO get rid of the bounds check and make sure the clipping doesn't overflow */
		if(!ptinrect(p, sp->fb->r)
		|| ((ropts & RODepth) && z <= getdepth(zr, p)))
			goto discard;

		/* interpolate z⁻¹ and get actual z */
		pcz = flerp(prim->v[0].p.w, prim->v[1].p.w, perc);
		pcz = 1.0/(pcz < ε1? ε1: pcz);

		/* perspective-correct attribute interpolation */
		perc *= prim->v[0].p.w * pcz;
		_lerpvertex(sp->v, prim->v+0, prim->v+1, perc);

		sp->p = p;
		c = prim->mtl->shaders->fs(sp);
		if(c.a == 0)			/* discard non-colors */
			goto discard;
		if(ropts & RODepth)
			putdepth(zr, p, z);
		if(ropts & ROAbuff)
			pushtoAbuf(sp->fb, p, c, z);
		else
			pixel(cr, p, c, ropts & ROBlend);
discard:
		if(steep) SWAP(int, &p.x, &p.y);

		e += Δe;
		if(e > dp.x){
			p.y += Δy;
			e -= 2*dp.x;
		}
	}
}

static Point3
_barycoords(Point2 p0, Point2 p1, Point2 p2, Point2 p)
{
	Point2 p0p1 = subpt2(p1, p0);
	Point2 p0p2 = subpt2(p2, p0);
	Point2 pp0  = subpt2(p0, p);

	Point3 v = crossvec3(Vec3(p0p2.x, p0p1.x, pp0.x), Vec3(p0p2.y, p0p1.y, pp0.y));

	/* handle degenerate triangles */
	if(fabs(v.z) < ε1)
		return Pt3(-1,-1,-1,1);
	/* barycoords and inverse signed double area (for the gradients) */
	return mulpt3((Point3){v.z - v.x - v.y, v.y, v.x, 1}, 1/v.z);
}

static void
initgradients(Gradients *∇, BPrimitive *prim, Point2 t[3], Point2 p0)
{
	∇->bc.p0 = _barycoords(t[0], t[1], t[2], p0);
	∇->bc.dx = mulpt3((Point3){
		t[2].y - t[1].y,
		t[0].y - t[2].y,
		t[1].y - t[0].y, 0}, ∇->bc.p0.w);
	∇->bc.dy = mulpt3((Point3){
		t[1].x - t[2].x,
		t[2].x - t[0].x,
		t[0].x - t[1].x, 0}, ∇->bc.p0.w);

	_berpvertex(&∇->v.v0, prim->v+0, prim->v+1, prim->v+2, ∇->bc.p0);
	_berpvertex(&∇->v.dx, prim->v+0, prim->v+1, prim->v+2, ∇->bc.dx);
	_berpvertex(&∇->v.dy, prim->v+0, prim->v+1, prim->v+2, ∇->bc.dy);

	/* fill rule offsets */
	if(!istoporleft(&t[1], &t[2])) ∇->bc.p0.x -= ε2 * ∇->bc.p0.w;
	if(!istoporleft(&t[2], &t[0])) ∇->bc.p0.y -= ε2 * ∇->bc.p0.w;
	if(!istoporleft(&t[0], &t[1])) ∇->bc.p0.z -= ε2 * ∇->bc.p0.w;
}

static Rectangle
mktribbox(Point3 p0, Point3 p1, Point3 p2, Rectangle wr)
{
	Point l[6], *e0, *e1;
	Rectangle r;

	l[0] = (Point){p0.x+0.5, p0.y+0.5};
	l[1] = (Point){p1.x+0.5, p1.y+0.5};
	l[2] = l[1];
	l[3] = (Point){p2.x+0.5, p2.y+0.5};
	l[4] = l[3];
	l[5] = l[0];

	r.min = (Point){ 100000, 100000};
	r.max = (Point){-100000,-100000};
	for(e0 = &l[0], e1 = &l[1]; e1 < l + nelem(l); e0 += 2, e1 += 2)
		if(_rectclipline(wr, e0, e1)){
			r.min.x = min(r.min.x, e0->x); r.min.x = min(r.min.x, e1->x);
			r.min.y = min(r.min.y, e0->y); r.min.y = min(r.min.y, e1->y);
			r.max.x = max(r.max.x, e0->x); r.max.x = max(r.max.x, e1->x);
			r.max.y = max(r.max.y, e0->y); r.max.y = max(r.max.y, e1->y);
		}
	/* exception when triangle surrounds the tile */
	if(r.min.x > r.max.x || r.min.y > r.max.y)
		return wr;
	r.max.x++;
	r.max.y++;
	/* simplified rectclip(2) */
	if(r.min.x < wr.min.x) r.min.x = wr.min.x;
	if(r.min.y < wr.min.y) r.min.y = wr.min.y;
	if(r.max.x > wr.max.x) r.max.x = wr.max.x;
	if(r.max.y > wr.max.y) r.max.y = wr.max.y;
	return r;
}

static void
rasterizetri(Rastertask *task)
{
	Shaderparams *sp;
	Raster *cr, *zr;
	BPrimitive *prim;
	Gradients ∇;
	BVertex v;
	Point p;
	Point2 t[3];
	Point3 bc;
	Color c;
	uint ropts;

	prim = &task->p;
	sp = task->fsp;

	cr = sp->fb->rasters;
	zr = cr->next;

	ropts = sp->camera->rendopts;

	task->wr = mktribbox(prim->v[0].p, prim->v[1].p, prim->v[2].p, task->wr);

	t[0] = (Point2){prim->v[0].p.x, prim->v[0].p.y, 1};
	t[1] = (Point2){prim->v[1].p.x, prim->v[1].p.y, 1};
	t[2] = (Point2){prim->v[2].p.x, prim->v[2].p.y, 1};

	/* perspective divide vertex attributes */
	_mulvertex(prim->v+0, prim->v[0].p.w);
	_mulvertex(prim->v+1, prim->v[1].p.w);
	_mulvertex(prim->v+2, prim->v[2].p.w);

	initgradients(&∇, prim, t, (Point2){task->wr.min.x+0.5, task->wr.min.y+0.5, 1});

	for(p.y = task->wr.min.y; p.y < task->wr.max.y; p.y++){
		bc = ∇.bc.p0;
		*sp->v = ∇.v.v0;
	for(p.x = task->wr.min.x; p.x < task->wr.max.x; p.x++){
//		if(p.x == task->wr.min.x || p.x == task->wr.max.x-1
//		|| p.y == task->wr.min.y || p.y == task->wr.max.y-1){
//			pixel(cr, p, (Color){1,0,0,1}, 0);
//			putdepth(zr, p, 1);
//		}
		if(bc.x < 0 || bc.y < 0 || bc.z < 0)
			goto discard;

		if((ropts & RODepth) && sp->v->p.z <= getdepth(zr, p))
			goto discard;

		/* perspective-correct attribute interpolation */
		v = *sp->v;
		_mulvertex(sp->v, 1.0/(sp->v->p.w < ε1? ε1: sp->v->p.w));

		sp->p = p;
		c = prim->mtl->shaders->fs(sp);
		*sp->v = v;
		if(c.a == 0)			/* discard non-colors */
			goto discard;
		if(ropts & RODepth)
			putdepth(zr, p, sp->v->p.z);
		if(ropts & ROAbuff)
			pushtoAbuf(sp->fb, p, c, sp->v->p.z);
		else
			pixel(cr, p, c, ropts & ROBlend);
discard:
		bc = addpt3(bc, ∇.bc.dx);
		_addvertex(sp->v, &∇.v.dx);
	}
		∇.bc.p0 = addpt3(∇.bc.p0, ∇.bc.dy);
		_addvertex(&∇.v.v0, &∇.v.dy);
	}
}

static void
rasterizer(void *arg)
{
	static void(*rasterfn[])(Rastertask*) = {
	 [PPoint]	rasterizept,
	 [PLine]	rasterizeline,
	 [PTriangle]	rasterizetri,
	};
	Rasterparam *rp;
	Rastertask task;
	Renderjob *job;
	BVertex v;
	Shaderparams fsp;

	rp = arg;
	threadsetname("rasterizer %d", rp->id);

	memset(&fsp, 0, sizeof fsp);
	fsp.v = &v;
	fsp.getuniform = sparams_getuniform;
	fsp.getattr = sparams_getattr;
	fsp.toraster = sparams_toraster;

	while(recv(rp->taskc, &task) > 0){
		job = task.job;
		if(job->rctl->doprof && job->times.Rn[rp->id].t0 == 0)
			job->times.Rn[rp->id].t0 = uptime();

		if(task.islast){
			if(job->camera->rendopts & ROAbuff)
				squashAbuf(job->fb, &task.wr, job->camera->rendopts & ROBlend);

			if(decref(job) == 0){
				if(job->rctl->doprof)
					job->times.Rn[rp->id].t1 = uptime();

				nbsend(job->donec, nil);
			}else if(job->rctl->doprof)
				job->times.Rn[rp->id].t1 = uptime();
			continue;
		}

		fsp.fb = task.job->fb;
		fsp.camera = task.job->camera;
		fsp.entity = task.entity;
		fsp.scene = task.job->scene;
		fsp.skybox = task.job->skybox;
		task.fsp = &fsp;
		(*rasterfn[task.p.type])(&task);
	}
}

static void
initworkrects(Rectangle *wr, int nwr, Rectangle *fbr)
{
	int i, Δy;

	wr[0] = *fbr;
	Δy = Dy(wr[0])/nwr;
	wr[0].max.y = wr[0].min.y + Δy;
	for(i = 1; i < nwr; i++)
		wr[i] = rectaddpt(wr[i-1], Pt(0,Δy));
	if(wr[nwr-1].max.y < fbr->max.y)
		wr[nwr-1].max.y = fbr->max.y;
}

static BPrimitive *
assembleprim(BPrimitive *d, Primitive *s, Model *m)
{
	Vertex *v;
	Point3 *p3;
	Point2 *p2;
	Color *c;
	BVertex *dv;
	ulong *sv;

	memset(d, 0, sizeof *d);
	d->type = s->type;
	if(s->tangent != NaI){
		p3 = bunchget(m->tangents, s->tangent);
		if(p3 != nil)
			d->tangent = *p3;
	}

	if(s->mtl == NaI)
		d->mtl = &defmtl;
	else{
		d->mtl = bunchget(m->materials, s->mtl);
		if(d->mtl == nil || d->mtl->shaders == nil)
			d->mtl = &defmtl;
	}

	for(dv = &d->v[0], sv = &s->v[0]; dv < d->v + s->type+1; dv++, sv++){
		/* must have at least a valid vertex and position */
		if(*sv == NaI)
			return nil;
		v = bunchget(m->verts, *sv);
		if(v == nil)
			return nil;

		if(v->p == NaI)
			return nil;
		p3 = bunchget(m->positions, v->p);
		if(p3 == nil)
			return nil;
		dv->p = *p3;

		if(v->n != NaI){
			p3 = bunchget(m->normals, v->n);
			if(p3 != nil)
				dv->n = *p3;
		}
		if(v->uv != NaI){
			p2 = bunchget(m->texcoords, v->uv);
			if(p2 != nil)
				dv->uv = *p2;
		}
		if(v->c != NaI){
			c = bunchget(m->colors, v->c);
			if(c != nil)
				dv->c = *c;
		}
		dv->tangent = d->tangent;
		dv->mtl = d->mtl;
	}
	return d;
}

static void
tiler(void *arg)
{
	Tilerparam *tp;
	Tilertask task;
	Rastertask rtask;
	Shaderparams vsp;
	Primitive *ep;			/* primitives to raster */
	BPrimitive prim, *p, *cp;
	Rectangle *wr, bbox;
	Channel **taskchans;
	ulong nproc;
	int i, np;

	tp = arg;
	threadsetname("tiler %d", tp->id);

	cp = _emalloc(16*sizeof(*cp));
	taskchans = tp->taskchans;
	nproc = tp->nproc;
	wr = _emalloc(nproc*sizeof(Rectangle));

	memset(&vsp, 0, sizeof vsp);
	vsp.getuniform = sparams_getuniform;
	vsp.getattr = sparams_getattr;
	vsp.setattr = sparams_setattr;

	while(recv(tp->taskc, &task) > 0){
		if(task.job->rctl->doprof
		&& task.job->times.Tn[tp->id].t0 == 0)
			task.job->times.Tn[tp->id].t0 = uptime();

		rtask.Commontask = task.Commontask;
		if(task.islast){
			if(task.job->rctl->doprof)
				task.job->times.Tn[tp->id].t1 = uptime();

			if(decref(task.job) == 0){
				if(task.job->camera->rendopts & ROAbuff)
					initworkrects(wr, nproc, &task.job->fb->r);

				task.job->ref = nproc;
				for(i = 0; i < nproc; i++){
					if(task.job->camera->rendopts & ROAbuff)
						rtask.wr = wr[i];
					send(taskchans[i], &rtask);
				}
			}
			continue;
		}
		vsp.fb = task.job->fb;
		vsp.camera = task.job->camera;
		vsp.entity = task.entity;
		vsp.scene = task.job->scene;

		initworkrects(wr, nproc, &vsp.fb->r);

		for(ep = task.eb; ep != task.ee; ep++){
			np = 1;	/* start with one. after clipping it might change */

			p = assembleprim(&prim, ep, vsp.entity->mdl);
			if(p == nil){
				fprint(2, "malformed primitive #%zd ent %s mdl %s\n",
					ep - (Primitive*)vsp.entity->mdl->prims->items,
					vsp.entity->name, vsp.entity->mdl->name);
				continue;
			}

			switch(p->type){
			case PPoint:
				vsp.v = &p->v[0];
				vsp.idx = 0;
				p->v[0].p = p->mtl->shaders->vs(&vsp);

				if(!isvisible(p->v[0].p))
					break;

				p->v[0].p = clip2ndc(p->v[0].p);
				p->v[0].p = ndc2viewport(vsp.fb, p->v[0].p);

				bbox.min.x = p->v[0].p.x;
				bbox.min.y = p->v[0].p.y;

				for(i = 0; i < nproc; i++)
					if(ptinrect(bbox.min, wr[i])){
						rtask.p = *p;
						send(taskchans[i], &rtask);
						break;
					}
				break;
			case PLine:
				for(i = 0; i < 2; i++){
					vsp.v = &p->v[i];
					vsp.idx = i;
					p->v[i].p = p->mtl->shaders->vs(&vsp);
				}

				if(!isvisible(p->v[0].p) || !isvisible(p->v[1].p)){
					np = _clipprimitive(p, cp);
					if(np < 1)
						break;
					p = cp;
				}

				p->v[0].p = clip2ndc(p->v[0].p);
				p->v[1].p = clip2ndc(p->v[1].p);
				p->v[0].p = ndc2viewport(vsp.fb, p->v[0].p);
				p->v[1].p = ndc2viewport(vsp.fb, p->v[1].p);

				bbox.min.x = min(p->v[0].p.x, p->v[1].p.x);
				bbox.min.y = min(p->v[0].p.y, p->v[1].p.y);
				bbox.max.x = max(p->v[0].p.x, p->v[1].p.x)+1;
				bbox.max.y = max(p->v[0].p.y, p->v[1].p.y)+1;

				for(i = 0; i < nproc; i++)
					if(RECTXRECT(bbox, wr[i])){
						rtask.wr = wr[i];
						rtask.p = *p;
						send(taskchans[i], &rtask);
					}
				break;
			case PTriangle:
				for(i = 0; i < 3; i++){
					vsp.v = &p->v[i];
					vsp.idx = i;
					p->v[i].p = p->mtl->shaders->vs(&vsp);
				}

				if(!isvisible(p->v[0].p) || !isvisible(p->v[1].p) || !isvisible(p->v[2].p)){
					np = _clipprimitive(p, cp);
					p = cp;
				}

				for(; np--; p++){
					p->v[0].p = clip2ndc(p->v[0].p);
					p->v[1].p = clip2ndc(p->v[1].p);
					p->v[2].p = clip2ndc(p->v[2].p);

					/* culling */
					if(isfacingback(p)){
						if(vsp.camera->cullmode == CullBack)
							continue;
					}else if(vsp.camera->cullmode == CullFront)
						continue;

					p->v[0].p = ndc2viewport(vsp.fb, p->v[0].p);
					p->v[1].p = ndc2viewport(vsp.fb, p->v[1].p);
					p->v[2].p = ndc2viewport(vsp.fb, p->v[2].p);

					bbox.min.x = min(min(p->v[0].p.x, p->v[1].p.x), p->v[2].p.x);
					bbox.min.y = min(min(p->v[0].p.y, p->v[1].p.y), p->v[2].p.y);
					bbox.max.x = max(max(p->v[0].p.x, p->v[1].p.x), p->v[2].p.x)+1;
					bbox.max.y = max(max(p->v[0].p.y, p->v[1].p.y), p->v[2].p.y)+1;

					for(i = 0; i < nproc; i++)
						if(RECTXRECT(bbox, wr[i])){
							rtask.wr = wr[i];
							rtask.p = *p;
							send(taskchans[i], &rtask);
						}
				}
				break;
			default: sysfatal("alien primitive detected");
			}
		}
	}
}

static void
entityproc(void *arg)
{
	Entityparam *ep;
	Channel **ttaskchans;
	Channel **rtaskchans;
	Tilerparam *tp;
	Rasterparam *rp;
	Entitytask task;
	Tilertask ttask;
	Primitive *eb, *ee;
	ulong stride, nprims, nproc, nworkers;
	int i;

	threadsetname("entityproc");

	ep = arg;

	nproc = ep->rctl->nprocs;
	if(nproc > 2)
		nproc /= 2;

	ttaskchans = _emalloc(nproc*sizeof(Channel*));
	rtaskchans = _emalloc(nproc*sizeof(Channel*));
	for(i = 0; i < nproc; i++){
		tp = _emalloc(sizeof *tp);
		tp->id = i;
		tp->taskc = ttaskchans[i] = chancreate(sizeof(Tilertask), 256);
		tp->taskchans = rtaskchans;
		tp->nproc = nproc;
		proccreate(tiler, tp, TILESTKSZ);
	}
	for(i = 0; i < nproc; i++){
		rp = _emalloc(sizeof *rp);
		rp->id = i;
		rp->taskc = rtaskchans[i] = chancreate(sizeof(Rastertask), 2048);
		proccreate(rasterizer, rp, PROCSTKSZ);
	}

	while(recv(ep->taskc, &task) > 0){
		if(task.job->rctl->doprof && task.job->times.E.t0 == 0)
			task.job->times.E.t0 = uptime();

		/* prof: initialize timing slots for the next stages */
		if(task.job->rctl->doprof && task.job->times.Tn == nil){
			assert(task.job->times.Rn == nil);
			task.job->times.Tn = _emalloc(nproc*sizeof(Rendertime));
			task.job->times.Rn = _emalloc(nproc*sizeof(Rendertime));
			memset(task.job->times.Tn, 0, nproc*sizeof(Rendertime));
			memset(task.job->times.Rn, 0, nproc*sizeof(Rendertime));
		}

		ttask.Commontask = task.Commontask;
		if(task.islast){
			task.job->ref = nproc;
			for(i = 0; i < nproc; i++)
				send(ttaskchans[i], &ttask);
			if(task.job->rctl->doprof)
				task.job->times.E.t1 = uptime();
			continue;
		}

		eb = task.entity->mdl->prims->items;
		nprims = task.entity->mdl->prims->nitems;
		ee = eb + nprims;

		if(nprims <= nproc){
			nworkers = nprims;
			stride = 1;
		}else{
			nworkers = nproc;
			stride = nprims/nproc;
		}

		for(i = 0; i < nworkers; i++){
			ttask.eb = eb + i*stride;
			ttask.ee = i == nworkers-1? ee: ttask.eb + stride;
			send(ttaskchans[i], &ttask);
		}
	}
}

static void
renderer(void *arg)
{
	Renderer *rctl;
	Renderjob *job;
	Scene *sc;
	Entity *ent;
	Entityparam *ep;
	Entitytask task;
	uvlong lastid;

	threadsetname("renderer");

	rctl = arg;
	lastid = 0;

	ep = _emalloc(sizeof *ep);
	ep->rctl = rctl;
	ep->taskc = chancreate(sizeof(Entitytask), 256);
	proccreate(entityproc, ep, PROCSTKSZ);

	while((job = recvp(rctl->jobq)) != nil){
		if(rctl->doprof)
			job->times.R.t0 = uptime();

		job->id = lastid++;
		sc = job->scene;
		if(sc->nents < 1){
			nbsend(job->donec, nil);
			continue;
		}

		if(job->camera->rendopts & ROAbuff)
			initAbuf(job->fb);

		memset(&task, 0, sizeof task);
		task.job = job;
		for(ent = sc->ents.next; ent != &sc->ents; ent = ent->next){
			task.entity = ent;
			send(ep->taskc, &task);
		}

		/* mark end of job */
		task.islast = 1;
		send(ep->taskc, &task);

		if(rctl->doprof)
			job->times.R.t1 = uptime();
	}
}

Renderer *
initgraphics(void)
{
	Renderer *r;
	char *nprocs;
	ulong nproc;

	nprocs = getenv("NPROC");
	if(nprocs == nil || (nproc = strtoul(nprocs, nil, 10)) < 2)
		nproc = 1;
	free(nprocs);

	r = _emalloc(sizeof *r);
	memset(r, 0, sizeof *r);
	r->jobq = chancreate(sizeof(Renderjob*), 8);
	r->nprocs = nproc;
	proccreate(renderer, r, PROCSTKSZ);
	return r;
}
