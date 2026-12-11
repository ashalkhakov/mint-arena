/*
===========================================================================
Copyright (C) 2026 the Daikatana restoration project

This file is part of Spearmint Source Code.

Spearmint Source Code is free software; you can redistribute it
and/or modify it under the terms of the GNU General Public License as
published by the Free Software Foundation; either version 3 of the License,
or (at your option) any later version.

Spearmint Source Code is distributed in the hope that it will be
useful, but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with Spearmint Source Code.  If not, see <http://www.gnu.org/licenses/>.
===========================================================================
*/
//
// cg_fx.c -- data-driven client effects. An effect is a text file,
// effects/<name>.efx, listing primitive blocks (Particle, Tail, Line,
// Electricity, Light, Emitter, OrientedParticle, Sound). Each block is a
// template: playing the effect makes "pieces" from it, each with its own
// random picks from the template's ranges. Pieces with a delay wait in a
// pending pool; live pieces move once a frame (CG_FX_Update) and are drawn
// once per view (CG_FX_AddToScene). Everything lives in fixed static pools,
// so this works the same in the QVM; when a pool is full, new pieces are
// dropped.
//

#include "cg_local.h"

#define FX_MAX_EFFECTS		256
#define FX_MAX_PRIMS		1024
#define FX_MAX_PIECES		2048
#define FX_MAX_PENDING		1024
#define FX_MAX_SHADERS		8
#define FX_MAX_MODELS		4
#define FX_MAX_SOUNDS		4
#define FX_MAX_VALUES		16		// tokens on one key line or in one list
#define FX_MAX_TOKEN		MAX_QPATH
#define FX_MAX_FILE			32768

#define FX_MIN_SPEED		10.0f	// a bouncing piece at rest below this

typedef enum {
	FXT_PARTICLE,
	FXT_ORIENTED,
	FXT_TAIL,
	FXT_LINE,
	FXT_ELECTRICITY,
	FXT_LIGHT,
	FXT_EMITTER,
	FXT_SOUND,
	FXT_IGNORED		// known to the format but not drawn here
} fxType_t;

typedef struct {
	const char	*name;
	fxType_t	type;
} fxTypeName_t;

static const fxTypeName_t fx_typeNames[] = {
	{ "Particle", FXT_PARTICLE },
	{ "OrientedParticle", FXT_ORIENTED },
	{ "Tail", FXT_TAIL },
	{ "Line", FXT_LINE },
	{ "Electricity", FXT_ELECTRICITY },
	{ "Light", FXT_LIGHT },
	{ "Emitter", FXT_EMITTER },
	{ "Sound", FXT_SOUND },
	{ "Decal", FXT_IGNORED },
	{ "Cylinder", FXT_IGNORED },
	{ "FxRunner", FXT_IGNORED },
	{ "CameraShake", FXT_IGNORED },
	{ "Flash", FXT_IGNORED },
	{ NULL, FXT_IGNORED }
};

// a word list: flag name -> bit
typedef struct {
	const char	*name;
	int			bit;
} fxFlagName_t;

// primitive "flags"
#define FXF_USE_ALPHA		0x0001
#define FXF_PHYSICS			0x0002
#define FXF_EXPENSIVE		0x0004
#define FXF_IMPACT_KILLS	0x0008
#define FXF_USE_MODEL		0x0010
#define FXF_GROWING			0x0020
#define FXF_SHADER_TIME		0x0040
#define FXF_DEPTH_HACK		0x0080

static const fxFlagName_t fx_primFlags[] = {
	{ "useAlpha", FXF_USE_ALPHA },
	{ "usePhysics", FXF_PHYSICS },
	{ "expensivePhysics", FXF_EXPENSIVE },
	{ "impactKills", FXF_IMPACT_KILLS },
	{ "useModel", FXF_USE_MODEL },
	{ "growing", FXF_GROWING },
	{ "setShaderTime", FXF_SHADER_TIME },
	{ "depthHack", FXF_DEPTH_HACK },
	{ NULL, 0 }
};

// primitive "spawnFlags"
#define FXS_ABSOLUTE_VEL	0x0001
#define FXS_ON_CYLINDER		0x0002
#define FXS_EVEN			0x0004

static const fxFlagName_t fx_spawnFlags[] = {
	{ "absoluteVel", FXS_ABSOLUTE_VEL },
	{ "orgOnCylinder", FXS_ON_CYLINDER },
	{ "evenDistribution", FXS_EVEN },
	{ NULL, 0 }
};

// curve "flags"
#define FXC_LINEAR			0x0001
#define FXC_NONLINEAR		0x0002
#define FXC_CLAMP			0x0004
#define FXC_WAVE			0x0008
#define FXC_RANDOM			0x0010

static const fxFlagName_t fx_curveFlags[] = {
	{ "linear", FXC_LINEAR },
	{ "nonlinear", FXC_NONLINEAR },
	{ "clamp", FXC_CLAMP },
	{ "wave", FXC_WAVE },
	{ "random", FXC_RANDOM },
	{ NULL, 0 }
};

// the curve groups; rgb is the only three-component one
enum { FXC_RGB, FXC_ALPHA, FXC_SIZE, FXC_LENGTH, FX_NUM_CURVES };
static const char *fx_curveNames[FX_NUM_CURVES] = { "rgb", "alpha", "size", "length" };

typedef struct {
	float		lo, hi;
} fxRange_t;

typedef struct {
	vec3_t		lo, hi;
} fxVecRange_t;

typedef struct {
	fxVecRange_t	start;		// scalar curves use [0]
	fxVecRange_t	end;
	qboolean		hasEnd;
	fxRange_t		parm;
	int				flags;
} fxCurve_t;

// one primitive block of an effect file
typedef struct {
	fxType_t		type;
	int				flags;
	int				spawnFlags;

	fxRange_t		count, life, delay, gravity;
	fxRange_t		radius, height;
	fxRange_t		rotation, rotationDelta, bounce;
	fxVecRange_t	origin, origin2, velocity, accel, angle;

	fxCurve_t		curves[FX_NUM_CURVES];

	int				numShaders, numModels, numSounds;
	qhandle_t		shaders[FX_MAX_SHADERS];
	qhandle_t		models[FX_MAX_MODELS];
	sfxHandle_t		sounds[FX_MAX_SOUNDS];
} fxPrim_t;

typedef struct {
	char		name[MAX_QPATH];
	qboolean	failed;			// the file is missing or broken; don't try again
	int			firstPrim;
	int			numPrims;
} fxEffect_t;

// a curve's picks for one piece
typedef struct {
	vec3_t		start, end;
	float		parm;
} fxCurveState_t;

// one live (or pending) piece
typedef struct {
	const fxPrim_t	*prim;
	int				birth, death;		// cg.time
	vec3_t			pos;
	vec3_t			end;				// lines' second point
	vec3_t			vel, accel;
	vec3_t			dir;				// last direction of travel, for tails
	vec3_t			axis[3];			// emitters: the model's; others: the effect's
	float			roll, rollSpeed;	// degrees, degrees a second
	float			bounce;				// elasticity
	qboolean		resting;			// physics stopped it
	qhandle_t		shader, model;
	fxCurveState_t	curves[FX_NUM_CURVES];
} fxPiece_t;

typedef struct {
	int			numEffects;
	fxEffect_t	effects[FX_MAX_EFFECTS];
	int			numPrims;
	fxPrim_t	prims[FX_MAX_PRIMS];

	int			numPieces;
	fxPiece_t	pieces[FX_MAX_PIECES];
	int			numPending;
	fxPiece_t	pending[FX_MAX_PENDING];
} fxState_t;

static fxState_t fx;

/*
===============================================================================

TOKENIZER

A small line-aware reader for the .efx text. Tokens are words, quoted
strings, or one of the brackets { } [ ]. Comments are // and C-style.

===============================================================================
*/

typedef struct {
	const char	*p;
	int			line;
	const char	*file;
} fxScript_t;

static char fx_values[FX_MAX_VALUES][FX_MAX_TOKEN];
static int	fx_numValues;

static void FX_Warn( const fxScript_t *s, const char *msg, const char *what ) {
	if ( fx_debug.integer ) {
		CG_Printf( S_COLOR_YELLOW "FX: %s, line %d: %s '%s'\n", s->file, s->line, msg, what );
	}
}

static qboolean FX_IsBracket( int c ) {
	return c == '{' || c == '}' || c == '[' || c == ']';
}

// moves to the next token; crosses line ends only if asked to
static qboolean FX_SkipWhite( fxScript_t *s, qboolean crossLines ) {
	for ( ;; ) {
		int c = *s->p;

		if ( !c ) {
			return qfalse;
		}
		if ( c == '\n' ) {
			if ( !crossLines ) {
				return qfalse;
			}
			s->line++;
			s->p++;
		} else if ( c <= ' ' ) {
			s->p++;
		} else if ( c == '/' && s->p[1] == '/' ) {
			while ( *s->p && *s->p != '\n' ) {
				s->p++;
			}
		} else if ( c == '/' && s->p[1] == '*' ) {
			// a block comment counts as space, even across lines
			s->p += 2;
			while ( *s->p && !( s->p[0] == '*' && s->p[1] == '/' ) ) {
				if ( *s->p == '\n' ) {
					s->line++;
				}
				s->p++;
			}
			if ( *s->p ) {
				s->p += 2;
			}
		} else {
			return qtrue;
		}
	}
}

// reads a token into out; "" at the end of the line (or file)
static qboolean FX_Next( fxScript_t *s, qboolean crossLines, char *out ) {
	int len = 0;

	out[0] = 0;
	if ( !FX_SkipWhite( s, crossLines ) ) {
		return qfalse;
	}
	if ( FX_IsBracket( *s->p ) ) {
		out[0] = *s->p++;
		out[1] = 0;
		return qtrue;
	}
	if ( *s->p == '"' ) {
		s->p++;
		while ( *s->p && *s->p != '"' && *s->p != '\n' ) {
			if ( len < FX_MAX_TOKEN - 1 ) {
				out[len++] = *s->p;
			}
			s->p++;
		}
		if ( *s->p == '"' ) {
			s->p++;
		}
	} else {
		while ( *s->p > ' ' && !FX_IsBracket( *s->p )
			&& !( s->p[0] == '/' && ( s->p[1] == '/' || s->p[1] == '*' ) ) ) {
			if ( len < FX_MAX_TOKEN - 1 ) {
				out[len++] = *s->p;
			}
			s->p++;
		}
	}
	out[len] = 0;
	return qtrue;
}

static void FX_Peek( fxScript_t *s, qboolean crossLines, char *out ) {
	fxScript_t save = *s;

	FX_Next( s, crossLines, out );
	*s = save;
}

static void FX_SkipRestOfLine( fxScript_t *s ) {
	char tok[FX_MAX_TOKEN];

	while ( FX_Next( s, qfalse, tok ) ) {
	}
}

// skips to the brace closing a group whose { was just read
static void FX_SkipGroup( fxScript_t *s ) {
	char tok[FX_MAX_TOKEN];
	int depth = 1;

	while ( depth > 0 && FX_Next( s, qtrue, tok ) ) {
		if ( !strcmp( tok, "{" ) ) {
			depth++;
		} else if ( !strcmp( tok, "}" ) ) {
			depth--;
		}
	}
}

typedef enum {
	FXE_EOF,		// the file ended inside a block
	FXE_CLOSE,		// the block's }
	FXE_VALUES,		// key and its values, in fx_values
	FXE_GROUP		// key {, the { read
} fxEntry_t;

// reads one line of a block: "key values...", "key [ list ]" or "key {"
static fxEntry_t FX_ReadEntry( fxScript_t *s, char *key ) {
	char tok[FX_MAX_TOKEN];

	fx_numValues = 0;
	if ( !FX_Next( s, qtrue, key ) ) {
		return FXE_EOF;
	}
	if ( !strcmp( key, "}" ) ) {
		return FXE_CLOSE;
	}
	if ( !strcmp( key, "{" ) ) {
		key[0] = 0;		// a nameless group
		return FXE_GROUP;
	}

	// the group's brace may be on this line or open the next one
	FX_Peek( s, qfalse, tok );
	if ( !tok[0] ) {
		FX_Peek( s, qtrue, tok );
		if ( strcmp( tok, "{" ) ) {
			return FXE_VALUES;		// a key with no value
		}
	}
	if ( !strcmp( tok, "{" ) ) {
		FX_Next( s, qtrue, tok );
		return FXE_GROUP;
	}

	if ( !strcmp( tok, "[" ) ) {
		// a list, which may span lines
		FX_Next( s, qfalse, tok );
		while ( FX_Next( s, qtrue, tok ) && strcmp( tok, "]" ) ) {
			if ( fx_numValues < FX_MAX_VALUES ) {
				Q_strncpyz( fx_values[fx_numValues++], tok, FX_MAX_TOKEN );
			}
		}
		FX_SkipRestOfLine( s );
		return FXE_VALUES;
	}

	// the values run to the end of the line, or to a } closing the block
	for ( ;; ) {
		FX_Peek( s, qfalse, tok );
		if ( !tok[0] || !strcmp( tok, "}" ) ) {
			break;
		}
		FX_Next( s, qfalse, tok );
		if ( fx_numValues < FX_MAX_VALUES ) {
			Q_strncpyz( fx_values[fx_numValues++], tok, FX_MAX_TOKEN );
		}
	}
	return FXE_VALUES;
}

/*
===============================================================================

PARSING VALUES

===============================================================================
*/

// one number is fixed, two a random pick between them
static void FX_ParseRange( fxRange_t *r ) {
	if ( fx_numValues >= 1 ) {
		r->lo = r->hi = atof( fx_values[0] );
	}
	if ( fx_numValues >= 2 ) {
		r->hi = atof( fx_values[1] );
	}
}

// three numbers are fixed x y z, six are min x y z then max x y z. Fewer
// than three fill the missing axes with 0, or with the last number given
// when "spread" (a grey for rgb).
static void FX_ParseVecRange( fxVecRange_t *v, qboolean spread ) {
	int i;

	if ( fx_numValues >= 6 ) {
		for ( i = 0; i < 3; i++ ) {
			v->lo[i] = atof( fx_values[i] );
			v->hi[i] = atof( fx_values[i + 3] );
		}
		return;
	}
	if ( !fx_numValues ) {
		return;
	}
	for ( i = 0; i < 3; i++ ) {
		if ( i < fx_numValues ) {
			v->lo[i] = atof( fx_values[i] );
		} else {
			v->lo[i] = spread ? v->lo[i - 1] : 0;
		}
	}
	VectorCopy( v->lo, v->hi );
}

static int FX_ParseFlags( const fxScript_t *s, const fxFlagName_t *names ) {
	int i, j, bits = 0;

	for ( i = 0; i < fx_numValues; i++ ) {
		for ( j = 0; names[j].name; j++ ) {
			if ( !Q_stricmp( fx_values[i], names[j].name ) ) {
				bits |= names[j].bit;
				break;
			}
		}
		if ( !names[j].name ) {
			FX_Warn( s, "unknown flag", fx_values[i] );
		}
	}
	return bits;
}

// a scalar curve value is a range kept in the [0] of a vector range
static void FX_ParseScalar( fxVecRange_t *v ) {
	fxRange_t r;

	r.lo = v->lo[0];
	r.hi = v->hi[0];
	FX_ParseRange( &r );
	v->lo[0] = r.lo;
	v->hi[0] = r.hi;
}

static void FX_ParseCurve( fxScript_t *s, fxCurve_t *c, qboolean isRGB ) {
	char key[FX_MAX_TOKEN];
	fxEntry_t entry;

	for ( ;; ) {
		entry = FX_ReadEntry( s, key );
		if ( entry == FXE_EOF ) {
			FX_Warn( s, "file ends inside group", key );
			return;
		}
		if ( entry == FXE_CLOSE ) {
			return;
		}
		if ( entry == FXE_GROUP ) {
			FX_Warn( s, "unknown group", key );
			FX_SkipGroup( s );
		} else if ( !Q_stricmp( key, "start" ) || !Q_stricmp( key, "end" ) ) {
			fxVecRange_t *v = !Q_stricmp( key, "start" ) ? &c->start : &c->end;

			if ( v == &c->end ) {
				c->hasEnd = qtrue;
			}
			if ( isRGB ) {
				FX_ParseVecRange( v, qtrue );
			} else {
				FX_ParseScalar( v );
			}
		} else if ( !Q_stricmp( key, "parm" ) ) {
			FX_ParseRange( &c->parm );
		} else if ( !Q_stricmp( key, "flags" ) ) {
			c->flags = FX_ParseFlags( s, fx_curveFlags );
		} else {
			FX_Warn( s, "unknown key", key );
		}
	}
}

/*
===============================================================================

LOADING

===============================================================================
*/

static void FX_InitPrim( fxPrim_t *p, fxType_t type ) {
	int i;

	memset( p, 0, sizeof( *p ) );
	p->type = type;
	p->count.lo = p->count.hi = 1;
	p->life.lo = p->life.hi = 50;
	p->radius.lo = p->radius.hi = 10;
	p->height.lo = p->height.hi = 10;
	p->bounce.lo = p->bounce.hi = 0.1f;
	for ( i = 0; i < FX_NUM_CURVES; i++ ) {
		VectorSet( p->curves[i].start.lo, 1, 1, 1 );
		VectorSet( p->curves[i].start.hi, 1, 1, 1 );
	}
}

static fxRange_t *FX_RangeKey( fxPrim_t *p, const char *key ) {
	if ( !Q_stricmp( key, "count" ) )			return &p->count;
	if ( !Q_stricmp( key, "life" ) )			return &p->life;
	if ( !Q_stricmp( key, "delay" ) )			return &p->delay;
	if ( !Q_stricmp( key, "gravity" ) )			return &p->gravity;
	if ( !Q_stricmp( key, "radius" ) )			return &p->radius;
	if ( !Q_stricmp( key, "height" ) )			return &p->height;
	if ( !Q_stricmp( key, "rotation" ) )		return &p->rotation;
	if ( !Q_stricmp( key, "rotationDelta" ) )	return &p->rotationDelta;
	if ( !Q_stricmp( key, "bounce" ) )			return &p->bounce;
	return NULL;
}

static fxVecRange_t *FX_VecKey( fxPrim_t *p, const char *key ) {
	if ( !Q_stricmp( key, "origin" ) )			return &p->origin;
	if ( !Q_stricmp( key, "origin2" ) )			return &p->origin2;
	if ( !Q_stricmp( key, "velocity" ) || !Q_stricmp( key, "vel" ) )		return &p->velocity;
	if ( !Q_stricmp( key, "acceleration" ) || !Q_stricmp( key, "accel" ) )	return &p->accel;
	if ( !Q_stricmp( key, "angle" ) )			return &p->angle;
	return NULL;
}

static void FX_ApplyKey( const fxScript_t *s, fxPrim_t *p, const char *key ) {
	fxRange_t *r;
	fxVecRange_t *v;
	int i;

	if ( ( r = FX_RangeKey( p, key ) ) != NULL ) {
		FX_ParseRange( r );
	} else if ( ( v = FX_VecKey( p, key ) ) != NULL ) {
		FX_ParseVecRange( v, qfalse );
	} else if ( !Q_stricmp( key, "flags" ) ) {
		p->flags = FX_ParseFlags( s, fx_primFlags );
	} else if ( !Q_stricmp( key, "spawnFlags" ) ) {
		p->spawnFlags = FX_ParseFlags( s, fx_spawnFlags );
	} else if ( !Q_stricmp( key, "shaders" ) || !Q_stricmp( key, "shader" ) ) {
		for ( i = 0; i < fx_numValues && p->numShaders < FX_MAX_SHADERS; i++ ) {
			p->shaders[p->numShaders++] = trap_R_RegisterShader( fx_values[i] );
		}
	} else if ( !Q_stricmp( key, "models" ) || !Q_stricmp( key, "model" ) ) {
		for ( i = 0; i < fx_numValues && p->numModels < FX_MAX_MODELS; i++ ) {
			p->models[p->numModels++] = trap_R_RegisterModel( fx_values[i] );
		}
	} else if ( !Q_stricmp( key, "sounds" ) || !Q_stricmp( key, "sound" ) ) {
		for ( i = 0; i < fx_numValues && p->numSounds < FX_MAX_SOUNDS; i++ ) {
			p->sounds[p->numSounds++] = trap_S_RegisterSound( fx_values[i], qfalse );
		}
	} else {
		FX_Warn( s, "unknown key", key );
	}
}

// reads the block after "TypeName {" into a new template of the effect
static void FX_ParsePrimitive( fxScript_t *s, fxEffect_t *e, const char *typeName ) {
	char key[FX_MAX_TOKEN];
	const fxTypeName_t *tn;
	fxPrim_t *p;
	fxEntry_t entry;
	int i;

	for ( tn = fx_typeNames; tn->name; tn++ ) {
		if ( !Q_stricmp( tn->name, typeName ) ) {
			break;
		}
	}
	if ( !tn->name || tn->type == FXT_IGNORED ) {
		FX_Warn( s, tn->name ? "primitive type not supported" : "unknown primitive type", typeName );
		FX_SkipGroup( s );
		return;
	}
	if ( fx.numPrims >= FX_MAX_PRIMS ) {
		CG_Printf( S_COLOR_YELLOW "FX: %s: too many primitives\n", s->file );
		FX_SkipGroup( s );
		return;
	}

	p = &fx.prims[fx.numPrims];
	FX_InitPrim( p, tn->type );
	for ( ;; ) {
		entry = FX_ReadEntry( s, key );
		if ( entry == FXE_EOF ) {
			FX_Warn( s, "file ends inside block", typeName );
			break;
		}
		if ( entry == FXE_CLOSE ) {
			break;
		}
		if ( entry == FXE_VALUES ) {
			FX_ApplyKey( s, p, key );
			continue;
		}
		for ( i = 0; i < FX_NUM_CURVES; i++ ) {
			if ( !Q_stricmp( key, fx_curveNames[i] ) ) {
				break;
			}
		}
		if ( i < FX_NUM_CURVES ) {
			FX_ParseCurve( s, &p->curves[i], i == FXC_RGB );
		} else {
			FX_Warn( s, "unknown group", key );
			FX_SkipGroup( s );
		}
	}
	fx.numPrims++;
	e->numPrims++;
}

static qboolean FX_LoadEffect( fxEffect_t *e ) {
	static char text[FX_MAX_FILE];
	char path[MAX_QPATH], tok[FX_MAX_TOKEN], next[FX_MAX_TOKEN];
	fileHandle_t f;
	fxScript_t s;
	int len;

	Com_sprintf( path, sizeof( path ), "effects/%s.efx", e->name );
	len = trap_FS_FOpenFile( path, &f, FS_READ );
	if ( len <= 0 ) {
		if ( f ) {
			trap_FS_FCloseFile( f );
		}
		if ( fx_debug.integer ) {
			CG_Printf( S_COLOR_YELLOW "FX: can't find %s\n", path );
		}
		return qfalse;
	}
	if ( len >= FX_MAX_FILE ) {
		CG_Printf( S_COLOR_YELLOW "FX: %s is too big\n", path );
		trap_FS_FCloseFile( f );
		return qfalse;
	}
	trap_FS_Read( text, len, f );
	text[len] = 0;
	trap_FS_FCloseFile( f );

	s.p = text;
	s.line = 1;
	s.file = path;
	e->firstPrim = fx.numPrims;
	e->numPrims = 0;

	// a word followed by { opens a primitive block; any other line out
	// here is a setting this module doesn't use
	while ( FX_Next( &s, qtrue, tok ) ) {
		if ( !strcmp( tok, "{" ) ) {
			FX_SkipGroup( &s );
			continue;
		}
		if ( !strcmp( tok, "}" ) ) {
			continue;
		}
		FX_Peek( &s, qtrue, next );
		if ( !strcmp( next, "{" ) ) {
			FX_Next( &s, qtrue, next );
			FX_ParsePrimitive( &s, e, tok );
		} else {
			FX_SkipRestOfLine( &s );
		}
	}
	return qtrue;
}

/*
===============================================================================

SPAWNING

===============================================================================
*/

static float FX_Pick( const fxRange_t *r ) {
	return r->lo + ( r->hi - r->lo ) * random();
}

static void FX_PickVec( const fxVecRange_t *v, vec3_t out ) {
	int i;

	for ( i = 0; i < 3; i++ ) {
		out[i] = v->lo[i] + ( v->hi[i] - v->lo[i] ) * random();
	}
}

// local x y z along the effect's forward, side and up
static void FX_ToWorld( const vec3_t local, vec3_t axis[3], vec3_t out ) {
	VectorScale( axis[0], local[0], out );
	VectorMA( out, local[1], axis[1], out );
	VectorMA( out, local[2], axis[2], out );
}

// a whole number between the range's ends; fx_countScale below 1 thins
// out random counts, rounding at random so the average stays right
static int FX_PickCount( const fxRange_t *r ) {
	int lo = (int)r->lo, hi = (int)r->hi, n;
	float scaled;

	if ( hi < lo ) {
		n = lo; lo = hi; hi = n;
	}
	if ( lo == hi ) {
		return lo;
	}
	n = lo + rand() % ( hi - lo + 1 );
	if ( fx_countScale.value < 1.0f ) {
		scaled = n * ( fx_countScale.value > 0 ? fx_countScale.value : 0 );
		n = (int)scaled;
		if ( random() < scaled - n ) {
			n++;
		}
	}
	return n;
}

// makes one piece from a template, all its random values picked now
static void FX_MakePiece( fxPiece_t *p, const fxPrim_t *prim, const vec3_t origin,
						vec3_t axis[3], const vec3_t lineEnd, int delay ) {
	vec3_t local, world, angles;
	int i, life;

	memset( p, 0, sizeof( *p ) );
	p->prim = prim;
	life = (int)FX_Pick( &prim->life );
	p->birth = cg.time + delay;
	p->death = p->birth + ( life > 0 ? life : 1 );

	FX_PickVec( &prim->origin, local );
	FX_ToWorld( local, axis, world );
	VectorAdd( origin, world, p->pos );
	if ( prim->spawnFlags & FXS_ON_CYLINDER ) {
		float a = random() * 2.0f * M_PI;
		float radius = FX_Pick( &prim->radius );
		float height = FX_Pick( &prim->height );

		VectorMA( p->pos, radius * cos( a ), axis[1], p->pos );
		VectorMA( p->pos, radius * sin( a ), axis[2], p->pos );
		VectorMA( p->pos, height * ( random() - 0.5f ), axis[0], p->pos );
	}

	if ( lineEnd ) {
		VectorCopy( lineEnd, p->end );
	} else {
		FX_PickVec( &prim->origin2, local );
		FX_ToWorld( local, axis, world );
		VectorAdd( origin, world, p->end );
	}

	FX_PickVec( &prim->velocity, local );
	if ( prim->spawnFlags & FXS_ABSOLUTE_VEL ) {
		VectorCopy( local, p->vel );
	} else {
		FX_ToWorld( local, axis, p->vel );
	}
	FX_PickVec( &prim->accel, local );
	FX_ToWorld( local, axis, p->accel );
	p->accel[2] += FX_Pick( &prim->gravity );		// gravity is the world's up
	if ( VectorNormalize2( p->vel, p->dir ) == 0 ) {
		VectorCopy( axis[0], p->dir );
	}

	if ( prim->type == FXT_EMITTER ) {
		vectoangles( axis[0], angles );
		FX_PickVec( &prim->angle, local );
		VectorAdd( angles, local, angles );
		AnglesToAxis( angles, p->axis );
	} else {
		for ( i = 0; i < 3; i++ ) {
			VectorCopy( axis[i], p->axis[i] );
		}
	}

	p->roll = FX_Pick( &prim->rotation );
	p->rollSpeed = FX_Pick( &prim->rotationDelta );
	p->bounce = FX_Pick( &prim->bounce );
	if ( prim->numShaders ) {
		p->shader = prim->shaders[rand() % prim->numShaders];
	}
	if ( prim->numModels ) {
		p->model = prim->models[rand() % prim->numModels];
	}

	for ( i = 0; i < FX_NUM_CURVES; i++ ) {
		const fxCurve_t *c = &prim->curves[i];
		fxCurveState_t *cs = &p->curves[i];

		FX_PickVec( &c->start, cs->start );
		if ( c->hasEnd ) {
			FX_PickVec( &c->end, cs->end );
		} else {
			VectorCopy( cs->start, cs->end );
		}
		cs->parm = FX_Pick( &c->parm );
	}
}

static void FX_Spawn( const fxEffect_t *e, const vec3_t origin, vec3_t axis[3], const vec3_t lineEnd ) {
	const fxPrim_t *prim;
	fxPiece_t *p;
	int i, j, n, delay;

	if ( cg.frametime == 0 ) {
		return;		// paused
	}
	for ( i = 0; i < e->numPrims; i++ ) {
		prim = &fx.prims[e->firstPrim + i];

		if ( prim->type == FXT_SOUND ) {
			if ( prim->numSounds ) {
				vec3_t org;

				VectorCopy( origin, org );
				trap_S_StartSound( org, ENTITYNUM_WORLD, CHAN_AUTO, prim->sounds[rand() % prim->numSounds] );
			}
			continue;
		}

		n = FX_PickCount( &prim->count );
		for ( j = 0; j < n; j++ ) {
			if ( prim->spawnFlags & FXS_EVEN ) {
				float frac = n > 1 ? (float)j / ( n - 1 ) : 0;

				delay = (int)( prim->delay.lo + ( prim->delay.hi - prim->delay.lo ) * frac );
			} else {
				delay = (int)FX_Pick( &prim->delay );
			}

			if ( delay > 0 ) {
				if ( fx.numPending >= FX_MAX_PENDING ) {
					continue;
				}
				p = &fx.pending[fx.numPending++];
			} else {
				if ( fx.numPieces >= FX_MAX_PIECES ) {
					continue;
				}
				p = &fx.pieces[fx.numPieces++];
				delay = 0;
			}
			FX_MakePiece( p, prim, origin, axis, lineEnd, delay );
		}
	}
}

static const fxEffect_t *FX_EffectForID( int id ) {
	if ( id < 1 || id > fx.numEffects || fx.effects[id - 1].failed ) {
		return NULL;
	}
	return &fx.effects[id - 1];
}

// forward becomes axis[0]; the other two are any perpendiculars
static void FX_AxisFromForward( const vec3_t fwd, vec3_t axis[3] ) {
	if ( VectorNormalize2( fwd, axis[0] ) == 0 ) {
		VectorSet( axis[0], 0, 0, 1 );
	}
	PerpendicularVector( axis[1], axis[0] );
	CrossProduct( axis[0], axis[1], axis[2] );
}

/*
===============================================================================

MOVING

===============================================================================
*/

// steps a piece dt seconds; qfalse when it dies on impact
static qboolean FX_MovePiece( fxPiece_t *p, float dt ) {
	const fxPrim_t *prim = p->prim;
	vec3_t next;
	trace_t tr;
	float d;

	if ( prim->type == FXT_LINE || prim->type == FXT_ELECTRICITY ) {
		return qtrue;		// lines stay where they were played
	}
	if ( p->resting || dt <= 0 ) {
		return qtrue;
	}

	VectorMA( p->vel, dt, p->accel, p->vel );
	VectorMA( p->pos, dt, p->vel, next );

	if ( ( prim->flags & ( FXF_PHYSICS | FXF_EXPENSIVE ) ) == ( FXF_PHYSICS | FXF_EXPENSIVE ) ) {
		CG_Trace( &tr, p->pos, NULL, NULL, next, ENTITYNUM_NONE, MASK_SOLID );
		if ( tr.startsolid ) {
			p->resting = qtrue;
			VectorClear( p->vel );
			return qtrue;
		}
		if ( tr.fraction < 1.0f ) {
			if ( prim->flags & FXF_IMPACT_KILLS ) {
				return qfalse;
			}
			// reflect about the surface, keeping a share of the speed
			VectorCopy( tr.endpos, p->pos );
			d = DotProduct( p->vel, tr.plane.normal );
			VectorMA( p->vel, -2.0f * d, tr.plane.normal, p->vel );
			VectorScale( p->vel, p->bounce, p->vel );
			p->bounce *= 0.5f;
			if ( VectorLength( p->vel ) < FX_MIN_SPEED ) {
				p->resting = qtrue;
				VectorClear( p->vel );
			} else {
				VectorNormalize2( p->vel, p->dir );
			}
			return qtrue;
		}
	}

	VectorCopy( next, p->pos );
	if ( VectorLengthSquared( p->vel ) > 0.0001f ) {
		VectorNormalize2( p->vel, p->dir );
	}
	return qtrue;
}

/*
===============================================================================

DRAWING

===============================================================================
*/

// how far a curve has gone from start (0) to end (1)
static float FX_CurveFrac( int flags, float parm, float t, float age ) {
	float sum = 0, p;
	int n = 0;

	if ( flags & FXC_WAVE ) {
		return 0.5f - 0.5f * cos( 2.0f * M_PI * parm * age );
	}
	if ( flags & FXC_RANDOM ) {
		return random();
	}
	p = Com_Clamp( 0.001f, 1.0f, parm * 0.01f );
	if ( flags & FXC_LINEAR ) {
		sum += t;
		n++;
	}
	if ( flags & FXC_NONLINEAR ) {
		sum += t <= p ? 0 : ( t - p ) / ( 1.0f - p );
		n++;
	}
	if ( flags & FXC_CLAMP ) {
		sum += t >= p ? 1 : t / p;
		n++;
	}
	return n ? sum / n : 0;
}

static void FX_CurveValue( const fxPiece_t *p, int curve, float t, float age, vec3_t out ) {
	const fxCurveState_t *cs = &p->curves[curve];
	float f = FX_CurveFrac( p->prim->curves[curve].flags, cs->parm, t, age );
	vec3_t delta;

	VectorSubtract( cs->end, cs->start, delta );
	VectorMA( cs->start, f, delta, out );
}

// rgb and alpha as bytes: with useAlpha as they are, otherwise rgb faded
// by alpha and alpha full, for additive shaders
static void FX_PieceColor( const fxPiece_t *p, float t, float age, byte rgba[4] ) {
	vec3_t rgb, a;
	float alpha;
	int k;

	FX_CurveValue( p, FXC_RGB, t, age, rgb );
	FX_CurveValue( p, FXC_ALPHA, t, age, a );
	alpha = Com_Clamp( 0, 1, a[0] );
	if ( !( p->prim->flags & FXF_USE_ALPHA ) ) {
		VectorScale( rgb, alpha, rgb );
		alpha = 1;
	}
	for ( k = 0; k < 3; k++ ) {
		rgba[k] = (byte)( Com_Clamp( 0, 1, rgb[k] ) * 255 );
	}
	rgba[3] = (byte)( alpha * 255 );
}

// sprites behind the eye or too near it aren't drawn
static qboolean FX_SpriteVisible( const fxPiece_t *p ) {
	vec3_t d;

	VectorSubtract( p->pos, cg.refdef.vieworg, d );
	if ( DotProduct( d, cg.refdef.viewaxis[0] ) < 0 ) {
		return qfalse;
	}
	if ( !( p->prim->flags & FXF_DEPTH_HACK ) && VectorLengthSquared( d ) < fx_nearCull.value ) {
		return qfalse;
	}
	return qtrue;
}

static void FX_AddPoly( qhandle_t shader, polyVert_t verts[4], const byte rgba[4] ) {
	int i, k;

	for ( i = 0; i < 4; i++ ) {
		verts[i].st[0] = ( i == 2 || i == 3 ) ? 1 : 0;
		verts[i].st[1] = ( i == 1 || i == 2 ) ? 1 : 0;
		for ( k = 0; k < 4; k++ ) {
			verts[i].modulate[k] = rgba[k];
		}
	}
	trap_R_AddPolyToScene( shader, 4, verts, 0, 0 );
}

// a quad from start to end, width wide, its flat side to the eye
static void FX_AddBeam( qhandle_t shader, const vec3_t start, const vec3_t end, float width, const byte rgba[4] ) {
	vec3_t a, b, side;
	polyVert_t verts[4];
	float half = width * 0.5f;

	VectorSubtract( start, cg.refdef.vieworg, a );
	VectorSubtract( end, cg.refdef.vieworg, b );
	CrossProduct( a, b, side );
	if ( VectorNormalize( side ) == 0 ) {
		return;		// seen end on
	}
	VectorMA( start, -half, side, verts[0].xyz );
	VectorMA( start, half, side, verts[1].xyz );
	VectorMA( end, half, side, verts[2].xyz );
	VectorMA( end, -half, side, verts[3].xyz );
	FX_AddPoly( shader, verts, rgba );
}

// a jagged bolt from the piece's origin to its end, new joints every frame
static void FX_AddBolt( const fxPiece_t *p, float t, float width, const byte rgba[4] ) {
	vec3_t dir, side, up, prev, joint;
	float len, amp;
	int i, n;

	VectorSubtract( p->end, p->pos, dir );
	len = VectorNormalize( dir );
	if ( p->prim->flags & FXF_GROWING ) {
		len *= t < 0.5f ? t * 2.0f : 1.0f;
	}
	if ( len <= 0.01f ) {
		return;
	}
	n = (int)( len / 32.0f );
	n = n < 4 ? 4 : n > 24 ? 24 : n;
	amp = len * 0.05f;
	PerpendicularVector( side, dir );
	CrossProduct( dir, side, up );

	VectorCopy( p->pos, prev );
	for ( i = 1; i <= n; i++ ) {
		VectorMA( p->pos, len * i / n, dir, joint );
		if ( i < n ) {
			VectorMA( joint, crandom() * amp, side, joint );
			VectorMA( joint, crandom() * amp, up, joint );
		}
		FX_AddBeam( p->shader, prev, joint, width, rgba );
		VectorCopy( joint, prev );
	}
}

static void FX_AddPiece( const fxPiece_t *p ) {
	const fxPrim_t *prim = p->prim;
	float age = cg.time - p->birth;
	float t = age / (float)( p->death - p->birth );
	float roll, size, c, s;
	vec3_t v, right, up, rgb, a;
	byte rgba[4];
	refEntity_t re;
	polyVert_t verts[4];
	int k;

	t = Com_Clamp( 0, 1, t );
	age *= 0.001f;
	roll = p->roll + p->rollSpeed * age;
	FX_CurveValue( p, FXC_SIZE, t, age, v );
	size = v[0];
	FX_PieceColor( p, t, age, rgba );

	switch ( prim->type ) {
	case FXT_PARTICLE:
		if ( !p->shader || size <= 0 || !FX_SpriteVisible( p ) ) {
			return;
		}
		memset( &re, 0, sizeof( re ) );
		re.reType = RT_SPRITE;
		VectorCopy( p->pos, re.origin );
		VectorCopy( p->pos, re.oldorigin );
		re.radius = size;
		re.rotation = roll;
		re.customShader = p->shader;
		for ( k = 0; k < 4; k++ ) {
			re.shaderRGBA[k] = rgba[k];
		}
		if ( prim->flags & FXF_SHADER_TIME ) {
			re.shaderTime = p->birth;
		}
		if ( prim->flags & FXF_DEPTH_HACK ) {
			re.renderfx |= RF_DEPTHHACK;
		}
		trap_R_AddRefEntityToScene( &re );
		break;

	case FXT_ORIENTED:
		if ( !p->shader || size <= 0 || !FX_SpriteVisible( p ) ) {
			return;
		}
		// a square in the plane facing the effect's forward, rolled
		c = cos( DEG2RAD( roll ) ) * size;
		s = sin( DEG2RAD( roll ) ) * size;
		VectorScale( p->axis[1], c, right );
		VectorMA( right, s, p->axis[2], right );
		VectorScale( p->axis[2], c, up );
		VectorMA( up, -s, p->axis[1], up );
		VectorSubtract( p->pos, right, verts[0].xyz );
		VectorSubtract( verts[0].xyz, up, verts[0].xyz );
		VectorSubtract( p->pos, right, verts[1].xyz );
		VectorAdd( verts[1].xyz, up, verts[1].xyz );
		VectorAdd( p->pos, right, verts[2].xyz );
		VectorAdd( verts[2].xyz, up, verts[2].xyz );
		VectorAdd( p->pos, right, verts[3].xyz );
		VectorSubtract( verts[3].xyz, up, verts[3].xyz );
		FX_AddPoly( p->shader, verts, rgba );
		break;

	case FXT_TAIL:
		if ( !p->shader || size <= 0 || !FX_SpriteVisible( p ) ) {
			return;
		}
		FX_CurveValue( p, FXC_LENGTH, t, age, v );
		VectorMA( p->pos, -v[0], p->dir, a );		// back along its travel
		FX_AddBeam( p->shader, p->pos, a, size, rgba );
		break;

	case FXT_LINE:
		if ( p->shader && size > 0 ) {
			FX_AddBeam( p->shader, p->pos, p->end, size, rgba );
		}
		break;

	case FXT_ELECTRICITY:
		if ( p->shader && size > 0 ) {
			FX_AddBolt( p, t, size, rgba );
		}
		break;

	case FXT_LIGHT:
		if ( size <= 0 ) {
			return;
		}
		FX_CurveValue( p, FXC_RGB, t, age, rgb );
		FX_CurveValue( p, FXC_ALPHA, t, age, a );
		VectorScale( rgb, Com_Clamp( 0, 1, a[0] ), rgb );
		trap_R_AddLightToScene( p->pos, size, 1.0f, rgb[0], rgb[1], rgb[2], 0 );
		break;

	case FXT_EMITTER:
		if ( !( prim->flags & FXF_USE_MODEL ) || !p->model || size <= 0 ) {
			return;
		}
		memset( &re, 0, sizeof( re ) );
		re.reType = RT_MODEL;
		re.hModel = p->model;
		VectorCopy( p->pos, re.origin );
		VectorCopy( p->pos, re.oldorigin );
		VectorCopy( p->pos, re.lightingOrigin );
		for ( k = 0; k < 3; k++ ) {
			VectorScale( p->axis[k], size, re.axis[k] );
		}
		re.nonNormalizedAxes = ( size != 1.0f );
		for ( k = 0; k < 4; k++ ) {
			re.shaderRGBA[k] = rgba[k];
		}
		if ( prim->flags & FXF_DEPTH_HACK ) {
			re.renderfx |= RF_DEPTHHACK;
		}
		trap_R_AddRefEntityToScene( &re );
		break;

	default:
		break;
	}
}

/*
===============================================================================

PUBLIC

===============================================================================
*/

void CG_FX_Init( void ) {
	memset( &fx, 0, sizeof( fx ) );
}

void CG_FX_Stop( void ) {
	fx.numPieces = 0;
	fx.numPending = 0;
}

int CG_FX_RegisterEffect( const char *name ) {
	char base[MAX_QPATH];
	fxEffect_t *e;
	int i;

	if ( !name || !name[0] ) {
		return 0;
	}
	COM_StripExtension( name, base, sizeof( base ) );
	for ( i = 0; i < fx.numEffects; i++ ) {
		if ( !Q_stricmp( fx.effects[i].name, base ) ) {
			return fx.effects[i].failed ? 0 : i + 1;
		}
	}
	if ( fx.numEffects >= FX_MAX_EFFECTS ) {
		CG_Printf( S_COLOR_YELLOW "FX: too many effects, %s not loaded\n", base );
		return 0;
	}

	// a failed load is remembered too, so it isn't retried every play
	e = &fx.effects[fx.numEffects++];
	Q_strncpyz( e->name, base, sizeof( e->name ) );
	if ( !FX_LoadEffect( e ) ) {
		e->failed = qtrue;
		return 0;
	}
	return fx.numEffects;
}

void CG_FX_PlayEffectID( int id, const vec3_t origin, const vec3_t fwd ) {
	const fxEffect_t *e = FX_EffectForID( id );
	vec3_t axis[3];

	if ( e ) {
		FX_AxisFromForward( fwd, axis );
		FX_Spawn( e, origin, axis, NULL );
	}
}

void CG_FX_PlayEffect( const char *name, const vec3_t origin, const vec3_t fwd ) {
	CG_FX_PlayEffectID( CG_FX_RegisterEffect( name ), origin, fwd );
}

void CG_FX_PlayEffectLine( const char *name, const vec3_t start, const vec3_t end ) {
	const fxEffect_t *e = FX_EffectForID( CG_FX_RegisterEffect( name ) );
	vec3_t dir, axis[3];

	if ( e ) {
		VectorSubtract( end, start, dir );
		FX_AxisFromForward( dir, axis );
		FX_Spawn( e, start, axis, end );
	}
}

void CG_FX_PlayEffectIDAxis( int id, const vec3_t origin, vec3_t axis[3] ) {
	const fxEffect_t *e = FX_EffectForID( id );

	if ( e ) {
		FX_Spawn( e, origin, axis, NULL );
	}
}

void CG_FX_Update( void ) {
	float dt = cg.frametime * 0.001f;
	fxPiece_t *p;
	int i;

	// move the living, dropping the dead
	for ( i = 0; i < fx.numPieces; ) {
		p = &fx.pieces[i];
		if ( cg.time >= p->death || cg.time < p->birth || !FX_MovePiece( p, dt ) ) {
			*p = fx.pieces[--fx.numPieces];
			continue;
		}
		i++;
	}

	// delayed pieces whose time has come are born now, for their full life
	for ( i = 0; i < fx.numPending; ) {
		p = &fx.pending[i];
		if ( p->birth > cg.time ) {
			i++;
			continue;
		}
		if ( fx.numPieces < FX_MAX_PIECES ) {
			fxPiece_t *born = &fx.pieces[fx.numPieces++];

			*born = *p;
			born->death = cg.time + ( p->death - p->birth );
			born->birth = cg.time;
		}
		*p = fx.pending[--fx.numPending];
	}
}

void CG_FX_AddToScene( void ) {
	int i;

	for ( i = 0; i < fx.numPieces; i++ ) {
		FX_AddPiece( &fx.pieces[i] );
	}
}
