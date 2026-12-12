#include <u.h>
#include <libc.h>
#include <thread.h>
#include <draw.h>
#include <memdraw.h>
#include <geometry.h>
#include "graphics.h"
#include "internal.h"

/*
 * references:
 * 	- https://learnopengl.com/Advanced-OpenGL/Cubemaps
 */
static Point3
skyboxvs(Shaderparams *sp)
{
	Point3 p;

	sp->setattr(sp, "dir", VAPoint, &sp->v->p);
	/* only rotate along with the camera */
	p = sp->v->p;
	p.w = 0; p = world2vcs(sp->camera, p);
	p.w = 1; p = vcs2clip(sp->camera, p);
	/* force the cube to always be on the far plane */
	p.z = -p.w;
	return p;
}

static Color
skyboxfs(Shaderparams *sp)
{
	Vertexattr *va;

	va = sp->getattr(sp, "dir");
	return samplecubemap(sp->scene->skybox, va->p, neartexsampler);
}

static Shadertab skyboxshader = {
	.name		= "*skybox*",
	.vs		= skyboxvs,
	.fs		= skyboxfs
};

static Material skyboxmtl = {
	.name		= "*skybox*",
	.shaders	= &skyboxshader
};

static Model *
mkskyboxmodel(void)
{
	static int indices[] = {
		/* front */
		0, 1, 4+1,	0, 4+1, 4+0,
		/* right */
		1, 2, 4+2,	1, 4+2, 4+1,
		/* bottom */
		0, 3, 2,	0, 2, 1,
		/* back */
		3, 4+3, 4+2,	3, 4+2, 2,
		/* left */
		0, 4+0, 4+3,	0, 4+3, 3,
		/* top */
		4+0, 4+1, 4+2,	4+0, 4+2, 4+3,
	};
	Model *m;
	Primitive t;
	Vertex v;
	Point3 p;
	int i, k;
//	int f, j;

	m = newmodel();
	t = mkprim(PTriangle);
	v = mkvert();

	t.mtl = m->addmaterial(m, skyboxmtl);

	/* build bottom and top quads around y-axis */
	p = Pt3(-0.5,-0.5,0.5,1);
	for(i = 0; i < 8; i++){
		if(i == 4)
			p.y++;
		v.p = m->addposition(m, p);
		m->addvert(m, v);
		p = qrotate(p, Vec3(0,1,0), PI/2);
	}

	for(i = 0; i < nelem(indices); i++){
//		f = i/6 % 6;
//		j = i/3 % 2;
		k = i % 3;
		t.v[k] = indices[i];
		if(k == 3-1){
			m->addprim(m, t);

//			Point3 p0, p1;
//			for(k = 0; k < 3; k++){
//				p0 = *(Point3*)bunchget(m->positions, t.v[k]);
//				p1 = *(Point3*)bunchget(m->positions, t.v[(k+1)%3]);
//				if(eqpt3(p0, p1))
//					fprint(2, "face %d disfigured (tri #%d, verts %d %V and %d %V)\n", f, j, k, p0, k+1, p1);
//			}
		}
	}

	return m;
}

static Renderjob *
allocjob(void)
{
	Renderjob *j;

	j = _emalloc(sizeof(Renderjob));
	j->camera = _emalloc(sizeof(Camera));
	j->donec = chancreate(sizeof(void*), 0);
	return j;
}

static void
freejob(Renderjob *j)
{
	chanfree(j->donec);
	free(j->camera);
	free(j);
}

static void
updatestats(Camera *c, uvlong v)
{
	c->stats.v = v;
	c->stats.n++;
	c->stats.acc += v;
	c->stats.avg = c->stats.acc/c->stats.n;
	c->stats.min = v < c->stats.min || c->stats.n == 1? v: c->stats.min;
	c->stats.max = v > c->stats.max || c->stats.n == 1? v: c->stats.max;
	c->stats.nframes++;
}

static void
verifycfg(Camera *c)
{
	assert(c->view != nil);
	if(c->projtype == PERSPECTIVE)
		assert(c->fov > 0 && c->fov < 180*DEG);
	assert(c->znear > 0 && c->znear < c->zfar);
}

Camera *
Camv(Viewport *v, Renderer *r, int p, double fov, double n, double f)
{
	Camera *c;

	if(v == nil)
		return nil;

	c = newcamera();
	c->view = v;
	c->rctl = r;
	configcamera(c, p, fov, n, f);
	return c;
}

Camera *
Cam(Rectangle vr, Renderer *r, int p, double fov, double n, double f)
{
	Viewport *v;

	v = mkviewport(vr);
	if(v == nil){
		werrstr("mkviewport: %r");
		return nil;
	}
	return Camv(v, r, p, fov, n, f);
}

Camera *
newcamera(void)
{
	Camera *c;

	c = _emalloc(sizeof *c);
	memset(c, 0, sizeof *c);
	c->rendopts = RODepth;
	c->mainjob = allocjob();
	c->skyjob = allocjob();
	return c;
}

void
delcamera(Camera *c)
{
	if(c == nil)
		return;
	rmviewport(c->view);
	freejob(c->mainjob);
	freejob(c->skyjob);
	free(c);
}

void
reloadcamera(Camera *c)
{
	double a;
	double l, r, b, t;

	verifycfg(c);

	switch(c->projtype){
	case ORTHOGRAPHIC:
		r = Dx(c->view->r)/2;
		t = Dy(c->view->r)/2;
		l = -r;
		b = -t;
		orthographic(c->proj, l, r, b, t, c->znear, c->zfar);
		break;
	case PERSPECTIVE:
		a = (double)Dx(c->view->r)/Dy(c->view->r);
		perspective(c->proj, c->fov, a, c->znear, c->zfar);
		break;
	default: sysfatal("unknown projection type");
	}

	memmove(c->invproj, c->proj, sizeof(Matrix3));
	invm3(c->invproj);
}

void
configcamera(Camera *c, int p, double fov, double n, double f)
{
	c->projtype = p;
	c->fov = fov;
	c->znear = n;
	c->zfar = f;
	reloadcamera(c);
}

void
placecamera(Camera *c, Scene *s, Point3 p, Point3 focus, Point3 up)
{
	c->scene = s;
	c->p = p;
	c->bz = focus.w == 0? focus: normvec3(subpt3(c->p, focus));
	c->bx = normvec3(crossvec3(up, c->bz));
	c->by = crossvec3(c->bz, c->bx);
}

void
movecamera(Camera *c, Point3 p)
{
	c->p = p.w == 0? addpt3(c->p, p): p;
}

void
rotatecamera(Camera *c, Point3 axis, double θ)
{
	c->bx = qrotate(c->bx, axis, θ);
	c->by = qrotate(c->by, axis, θ);
	c->bz = qrotate(c->bz, axis, θ);
}

void
aimcamera(Camera *c, Point3 focus)
{
	c->bz = focus.w == 0? focus: normvec3(subpt3(c->p, focus));
	c->bx = normvec3(crossvec3(c->by, c->bz));
	c->by = crossvec3(c->bz, c->bx);
}

static void
printtimings(Renderjob *job)
{
	int i;

	fprint(2, "R %llud %llud\nE %llud %llud\n",
		job->times.R.t0, job->times.R.t1,
		job->times.E.t0, job->times.E.t1);
	for(i = 0; i < job->rctl->nprocs/2; i++)
		fprint(2, "T%d %llud %llud\n", i,
			job->times.Tn[i].t0, job->times.Tn[i].t1);
	for(i = 0; i < job->rctl->nprocs/2; i++)
		fprint(2, "r%d %llud %llud\n", i,
			job->times.Rn[i].t0, job->times.Rn[i].t1);
	fprint(2, "\n");
}

void
shootcamera(Camera *c)
{
	static QLock scnlk;
	static Scene *skyboxscene;
	Model *mdl;
	Framebufctl *fbctl;
	Renderjob *job, *sjob;
	uvlong t0, t1;

	if(c == nil || c->view == nil || c->rctl == nil || c->scene == nil)
		return;

	job = c->mainjob;
	if(c->rctl->doprof)
		memset(&job->times, 0, sizeof(job->times));
	job->rctl = c->rctl;
	fbctl = c->view->fbctl;
	job->fb = fbctl->getbb(fbctl);
	*job->camera = *c;

	t0 = uptime();
	sendp(c->rctl->jobq, job);
	/*
	 * if the scene has a skybox, do another render pass,
	 * filling in the pixels left untouched.
	 */
	sjob = nil;
	if(c->scene->skybox != nil){
		qlock(&scnlk);
		if(skyboxscene == nil){
			skyboxscene = newscene("skybox");
			mdl = mkskyboxmodel();
			skyboxscene->addent(skyboxscene, newentity("skybox", mdl));
		}
		qunlock(&scnlk);

		sjob = c->skyjob;
		if(c->rctl->doprof)
			memset(&sjob->times, 0, sizeof(sjob->times));
		sjob->rctl = job->rctl;
		sjob->fb = job->fb;
		*sjob->camera = *job->camera;

		sjob->camera->cullmode = CullNone;
		sjob->camera->fov = 90*DEG;
		reloadcamera(sjob->camera);
		sjob->camera->scene = skyboxscene;	/* TODO duplicate scene to avoid a race on the next line */
		sjob->camera->scene->skybox = c->scene->skybox;

		sendp(c->rctl->jobq, sjob);
		recvp(sjob->donec);
	}else
		recvp(job->donec);
	t1 = uptime();
	fbctl->swap(fbctl);
	fbctl->reset(fbctl);

	updatestats(c, t1-t0);
	if(c->rctl->doprof){
		printtimings(job);
		free(job->times.Tn);
		free(job->times.Rn);
		if(sjob != nil){
			printtimings(sjob);
			free(sjob->times.Tn);
			free(sjob->times.Rn);
		}
	}
}
