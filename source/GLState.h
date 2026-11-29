#pragma once

#include <FFGLSDK.h>

namespace jackpot
{
/**
    Everything of the host's that InitGL, ProcessOpenGL and DeInitGL touch, put
    back as it was: the fleet's `HostGLState`, saved on the way in and restored
    on every way out, the early failures included.

    FFGL asks for the context back in a default state, and Resolume renders the
    rest of the composition with whatever it finds -- a plugin that leaves the
    host's vertex array unbound or its program changed is one that makes the
    *next* thing drawn look broken, which is where the bug report comes from.

    Up to 0.2.0 only ProcessOpenGL was guarded (boreal's SavedGLState), and not
    wholly. InitGL made the shower's vertex array and buffers and left the
    host's vertex array and array buffer at 0, and its textures on whatever
    unit the host had active (wetplate, toner and fax leaked exactly that).
    Each draw left the program at 0 (`ffglex::ScopedShaderBinding` resets to 0
    rather than restoring) and units 0-5 unbound rather than the host's
    textures there, bound the host's framebuffer for both drawing and reading,
    left the depth function, depth mask and clear depth the shower's, and the
    renderbuffer binding at 0.

    It also gives the plugin the state it assumes: no blending, depth test,
    scissor or culling (any of which the host may have left on, and each of
    which turns the full-frame pass into something else), texture unit 0
    active, and no pixel unpack or pack buffer, with rows uploaded packed --
    a host's unpack buffer turns the atlas and ball uploads' pointers into
    offsets into that buffer, and a row length shears every row.
*/
struct HostGLState
{
	/// The game pass binds units 0-5 (clip or blank, glyph atlas, symbols, the
	/// lottery's balls, the wheel's labels, the shower's pieces); the uploads
	/// and InitGL bind on unit 0, which this makes active before any of them.
	static constexpr int kUnits = 6;

	GLint viewport[ 4 ]      = {};
	GLfloat clearColour[ 4 ] = {};
	GLfloat clearDepth       = 1.0f;
	GLboolean blend = GL_FALSE, depthTest = GL_FALSE, scissorTest = GL_FALSE, cullFace = GL_FALSE;
	GLboolean programPointSize = GL_FALSE, depthMask = GL_TRUE;
	GLint blendSrcRGB = GL_ONE, blendDstRGB = GL_ZERO, blendSrcAlpha = GL_ONE, blendDstAlpha = GL_ZERO;
	GLint depthFunc = GL_LESS;
	GLint program = 0, vertexArray = 0, arrayBuffer = 0, packBuffer = 0, unpackBuffer = 0, renderbuffer = 0;
	GLint drawFramebuffer = 0, readFramebuffer = 0;
	GLint packAlignment = 4, packRowLength = 0, unpackAlignment = 4, unpackRowLength = 0;
	GLint activeTexture = GL_TEXTURE0;
	GLint textures[ kUnits ] = {};

	HostGLState()
	{
		glGetIntegerv( GL_VIEWPORT, viewport );
		glGetFloatv( GL_COLOR_CLEAR_VALUE, clearColour );
		glGetFloatv( GL_DEPTH_CLEAR_VALUE, &clearDepth );
		blend            = glIsEnabled( GL_BLEND );
		depthTest        = glIsEnabled( GL_DEPTH_TEST );
		scissorTest      = glIsEnabled( GL_SCISSOR_TEST );
		cullFace         = glIsEnabled( GL_CULL_FACE );
		programPointSize = glIsEnabled( GL_PROGRAM_POINT_SIZE );
		glGetBooleanv( GL_DEPTH_WRITEMASK, &depthMask );
		glGetIntegerv( GL_DEPTH_FUNC, &depthFunc );
		glGetIntegerv( GL_BLEND_SRC_RGB, &blendSrcRGB );
		glGetIntegerv( GL_BLEND_DST_RGB, &blendDstRGB );
		glGetIntegerv( GL_BLEND_SRC_ALPHA, &blendSrcAlpha );
		glGetIntegerv( GL_BLEND_DST_ALPHA, &blendDstAlpha );
		glGetIntegerv( GL_CURRENT_PROGRAM, &program );
		glGetIntegerv( GL_VERTEX_ARRAY_BINDING, &vertexArray );
		glGetIntegerv( GL_ARRAY_BUFFER_BINDING, &arrayBuffer );
		glGetIntegerv( GL_PIXEL_PACK_BUFFER_BINDING, &packBuffer );
		glGetIntegerv( GL_PIXEL_UNPACK_BUFFER_BINDING, &unpackBuffer );
		glGetIntegerv( GL_RENDERBUFFER_BINDING, &renderbuffer );
		glGetIntegerv( GL_DRAW_FRAMEBUFFER_BINDING, &drawFramebuffer );
		glGetIntegerv( GL_READ_FRAMEBUFFER_BINDING, &readFramebuffer );
		glGetIntegerv( GL_PACK_ALIGNMENT, &packAlignment );
		glGetIntegerv( GL_PACK_ROW_LENGTH, &packRowLength );
		glGetIntegerv( GL_UNPACK_ALIGNMENT, &unpackAlignment );
		glGetIntegerv( GL_UNPACK_ROW_LENGTH, &unpackRowLength );
		glGetIntegerv( GL_ACTIVE_TEXTURE, &activeTexture );
		for( int u = 0; u < kUnits; ++u )
		{
			glActiveTexture( static_cast< GLenum >( GL_TEXTURE0 + u ) );
			glGetIntegerv( GL_TEXTURE_BINDING_2D, &textures[ u ] );
		}
		glActiveTexture( GL_TEXTURE0 );

		glDisable( GL_BLEND );
		glDisable( GL_DEPTH_TEST );
		glDisable( GL_SCISSOR_TEST );
		glDisable( GL_CULL_FACE );
		glBindBuffer( GL_PIXEL_PACK_BUFFER, 0 );
		glBindBuffer( GL_PIXEL_UNPACK_BUFFER, 0 );
		glPixelStorei( GL_PACK_ROW_LENGTH, 0 );
		glPixelStorei( GL_UNPACK_ROW_LENGTH, 0 );
	}

	~HostGLState()
	{
		for( int u = kUnits - 1; u >= 0; --u )
		{
			glActiveTexture( static_cast< GLenum >( GL_TEXTURE0 + u ) );
			glBindTexture( GL_TEXTURE_2D, static_cast< GLuint >( textures[ u ] ) );
		}
		glActiveTexture( static_cast< GLenum >( activeTexture ) );
		glUseProgram( static_cast< GLuint >( program ) );
		glBindVertexArray( static_cast< GLuint >( vertexArray ) );
		glBindBuffer( GL_ARRAY_BUFFER, static_cast< GLuint >( arrayBuffer ) );
		glBindBuffer( GL_PIXEL_PACK_BUFFER, static_cast< GLuint >( packBuffer ) );
		glBindBuffer( GL_PIXEL_UNPACK_BUFFER, static_cast< GLuint >( unpackBuffer ) );
		glBindRenderbuffer( GL_RENDERBUFFER, static_cast< GLuint >( renderbuffer ) );
		glBindFramebuffer( GL_DRAW_FRAMEBUFFER, static_cast< GLuint >( drawFramebuffer ) );
		glBindFramebuffer( GL_READ_FRAMEBUFFER, static_cast< GLuint >( readFramebuffer ) );
		glPixelStorei( GL_PACK_ALIGNMENT, packAlignment );
		glPixelStorei( GL_PACK_ROW_LENGTH, packRowLength );
		glPixelStorei( GL_UNPACK_ALIGNMENT, unpackAlignment );
		glPixelStorei( GL_UNPACK_ROW_LENGTH, unpackRowLength );
		glViewport( viewport[ 0 ], viewport[ 1 ], viewport[ 2 ], viewport[ 3 ] );
		glClearColor( clearColour[ 0 ], clearColour[ 1 ], clearColour[ 2 ], clearColour[ 3 ] );
		glClearDepth( clearDepth );
		glDepthFunc( static_cast< GLenum >( depthFunc ) );
		glDepthMask( depthMask );
		glBlendFuncSeparate( static_cast< GLenum >( blendSrcRGB ), static_cast< GLenum >( blendDstRGB ),
		                     static_cast< GLenum >( blendSrcAlpha ), static_cast< GLenum >( blendDstAlpha ) );
		set( GL_BLEND, blend );
		set( GL_DEPTH_TEST, depthTest );
		set( GL_SCISSOR_TEST, scissorTest );
		set( GL_CULL_FACE, cullFace );
		set( GL_PROGRAM_POINT_SIZE, programPointSize );
	}

	HostGLState( const HostGLState& )            = delete;
	HostGLState& operator=( const HostGLState& ) = delete;

private:
	static void set( GLenum cap, GLboolean on )
	{
		if( on )
			glEnable( cap );
		else
			glDisable( cap );
	}
};

/// Bind `texture` to `unit` by hand. Six units is past what the scoped
/// bindings can unwind: every `ffglex::Scoped2DTextureBinding` clears to 0 on
/// exit on whichever unit is active THEN, so interleaved scopes are only right
/// for two. HostGLState puts every unit the draw used back as it found it.
inline void bindUnit( int unit, GLuint texture )
{
	glActiveTexture( static_cast< GLenum >( GL_TEXTURE0 + unit ) );
	glBindTexture( GL_TEXTURE_2D, texture );
}

} // namespace jackpot
