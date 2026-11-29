/**
    jptest -- render Jackpot offline, and measure what its games are doing.

    It drives the REAL plugin class, through the same ProcessOpenGL a host
    calls, on a synthetic 60 fps clock, in a headless CGL context, with the
    planners run on the render thread (`SetSynchronousForTest`) so a play starts
    on the frame it is asked for and every run is the same run. The physics and
    outcome checks read the plan the plugin is drawing; the picture checks read
    the pixels the shipped shaders drew.

        jptest --out /tmp/jackpot.png              the source, after a play
        jptest --over --out /tmp/o.png             the Over effect on the harness's card
        jptest --list                              every parameter and its default
        jptest --film N                            N frames, raw RGBA on stdout
        jptest --pipe                              raw frames in (Over), raw frames out
        jptest --offline                           the checks that need no GL context (CI)
        jptest --film N --repeat 3 --host-ms       every instant drawn three times, in milliseconds, as Resolume does

    `--script` is the fleet's cue format: `frame  Parameter Name  value` lines,
    held before the first key and after the last, linearly interpolated
    between. A button press is three keys (0, 1, 0).

    The claims, one flag each -- see README "Building and testing".
*/

#include "Controls.h"
#include "Craps.h"
#include "Jackpot.h"
#include "Lottery.h"
#include "MoneyWheel.h"
#include "Physics.h"
#include "Roulette.h"
#include "Shaders.h"
#include "Shower.h"
#include "Slots.h"
#include "SymbolArt.h"
#include "Typeface.h"
#include "FileBytes.h"
#include "WheelFace.h"

#include <OpenGL/OpenGL.h>
#include <OpenGL/gl3.h>
#include <pthread/introspection.h>
#include <sys/stat.h>
#include <zlib.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <sys/time.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace jackpot;
using dice::AxisAngle;
using dice::FromMatrix;
using dice::ToMatrix;
using dice::Length;
using dice::Dot;
using dice::Normalise;
using dice::Transpose;

namespace
{
using Floats = std::vector< float >;
using Bytes  = std::vector< unsigned char >;

//---------------------------------------------------------------------------
// Reporting.
//---------------------------------------------------------------------------
int g_failures = 0;

std::string fmt( const char* format, ... )
{
	char buffer[ 2048 ];
	va_list args;
	va_start( args, format );
	std::vsnprintf( buffer, sizeof( buffer ), format, args );
	va_end( args );
	return buffer;
}

void Check( bool condition, const std::string& message )
{
	std::printf( "  %s  %s\n", condition ? "ok  " : "FAIL", message.c_str() );
	if( !condition )
		++g_failures;
}

int Verdict()
{
	std::printf( "\n  %s\n", g_failures == 0 ? "PASS" : "FAIL" );
	return g_failures == 0 ? 0 : 1;
}

//---------------------------------------------------------------------------
// PNG and context: boreal's harness, unchanged.
//---------------------------------------------------------------------------
void putU32( Bytes& out, uint32_t value )
{
	out.push_back( static_cast< unsigned char >( value >> 24 ) );
	out.push_back( static_cast< unsigned char >( value >> 16 ) );
	out.push_back( static_cast< unsigned char >( value >> 8 ) );
	out.push_back( static_cast< unsigned char >( value ) );
}

void putChunk( Bytes& out, const char* type, const Bytes& data )
{
	putU32( out, static_cast< uint32_t >( data.size() ) );
	const size_t start = out.size();
	out.insert( out.end(), type, type + 4 );
	out.insert( out.end(), data.begin(), data.end() );
	uLong crc = crc32( 0L, Z_NULL, 0 );
	crc       = crc32( crc, out.data() + start, static_cast< uInt >( 4 + data.size() ) );
	putU32( out, static_cast< uint32_t >( crc ) );
}

/// `rgba` is floats, row 0 at the BOTTOM (GL's order); the file is written top
/// row first, which is the only place anything here flips.
bool writePng( const std::string& path, int width, int height, const Floats& rgba )
{
	Bytes raw;
	raw.reserve( static_cast< size_t >( height ) * ( 1 + static_cast< size_t >( width ) * 4 ) );
	for( int y = height - 1; y >= 0; --y )
	{
		raw.push_back( 0 );
		for( int x = 0; x < width; ++x )
			for( int c = 0; c < 4; ++c )
			{
				const float v = rgba[ ( static_cast< size_t >( y ) * width + x ) * 4 + c ];
				raw.push_back( static_cast< unsigned char >( std::lround( std::clamp( v, 0.0f, 1.0f ) * 255.0f ) ) );
			}
	}

	uLongf compressedSize = compressBound( static_cast< uLong >( raw.size() ) );
	Bytes compressed( compressedSize );
	if( compress2( compressed.data(), &compressedSize, raw.data(), static_cast< uLong >( raw.size() ), 6 ) != Z_OK )
		return false;
	compressed.resize( compressedSize );

	Bytes png = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n' };
	Bytes ihdr;
	putU32( ihdr, static_cast< uint32_t >( width ) );
	putU32( ihdr, static_cast< uint32_t >( height ) );
	ihdr.insert( ihdr.end(), { 8, 6, 0, 0, 0 } );
	putChunk( png, "IHDR", ihdr );
	putChunk( png, "IDAT", compressed );
	putChunk( png, "IEND", {} );

	FILE* file = fopen( path.c_str(), "wb" );
	if( file == nullptr )
		return false;
	const size_t written = fwrite( png.data(), 1, png.size(), file );
	fclose( file );
	return written == png.size();
}

CGLContextObj createContext()
{
	//Accelerated first; fall back so the harness still runs somewhere without
	//a GPU, where it will at least prove the shaders compile.
	const CGLPixelFormatAttribute accelerated[] = {
		kCGLPFAOpenGLProfile, static_cast< CGLPixelFormatAttribute >( kCGLOGLPVersion_GL4_Core ),
		kCGLPFAAccelerated,
		kCGLPFAColorSize, static_cast< CGLPixelFormatAttribute >( 24 ),
		kCGLPFAAlphaSize, static_cast< CGLPixelFormatAttribute >( 8 ),
		static_cast< CGLPixelFormatAttribute >( 0 )
	};
	const CGLPixelFormatAttribute software[] = {
		kCGLPFAOpenGLProfile, static_cast< CGLPixelFormatAttribute >( kCGLOGLPVersion_GL4_Core ),
		kCGLPFAColorSize, static_cast< CGLPixelFormatAttribute >( 24 ),
		kCGLPFAAlphaSize, static_cast< CGLPixelFormatAttribute >( 8 ),
		static_cast< CGLPixelFormatAttribute >( 0 )
	};

	CGLPixelFormatObj format = nullptr;
	GLint formatCount        = 0;
	if( CGLChoosePixelFormat( accelerated, &format, &formatCount ) != kCGLNoError || format == nullptr )
	{
		if( CGLChoosePixelFormat( software, &format, &formatCount ) != kCGLNoError || format == nullptr )
			return nullptr;
	}

	CGLContextObj context = nullptr;
	const CGLError error  = CGLCreateContext( format, nullptr, &context );
	CGLDestroyPixelFormat( format );
	if( error != kCGLNoError )
		return nullptr;

	CGLSetCurrentContext( context );
	return context;
}

const char* kindName( unsigned int type )
{
	switch( type )
	{
	case FF_TYPE_BOOLEAN: return "bool";
	case FF_TYPE_EVENT: return "event";
	case FF_TYPE_RED: return "red";
	case FF_TYPE_GREEN: return "green";
	case FF_TYPE_BLUE: return "blue";
	case FF_TYPE_OPTION: return "option";
	case FF_TYPE_BUFFER: return "buffer";
	case FF_TYPE_STANDARD: return "standard";
	case FF_TYPE_TEXT: return "text";
	case FF_TYPE_FILE: return "file";
	case FF_TYPE_INTEGER: return "integer";
	default: return "other";
	}
}

using Track = std::vector< std::pair< int, float > >;

/// The whole of `text` as a number. strtof alone reads "Fixed" as 0 and says
/// nothing, which renders a picture that looks deliberate and is wrong.
bool parseNumber( const std::string& text, float& out )
{
	char* end         = nullptr;
	const float value = std::strtof( text.c_str(), &end );
	if( text.empty() || end != text.c_str() + text.size() )
		return false;
	out = value;
	return true;
}

std::map< std::string, Track > loadScript( const std::string& path, std::string& error )
{
	std::map< std::string, Track > tracks;
	std::ifstream file( path );
	if( !file )
	{
		error = "cannot open " + path;
		return tracks;
	}

	std::string line;
	int lineNumber = 0;
	while( std::getline( file, line ) )
	{
		++lineNumber;
		const size_t hash = line.find( '#' );
		if( hash != std::string::npos )
			line.erase( hash );
		std::istringstream in( line );

		int frame = 0;
		if( !( in >> frame ) )
			continue;

		//The name is everything up to the last token: parameters have spaces
		//in them ("Spin Time") and the value never does.
		std::vector< std::string > words;
		std::string word;
		while( in >> word )
			words.push_back( word );
		if( words.size() < 2 )
		{
			error = path + ":" + std::to_string( lineNumber ) + ": expected `frame Parameter Name value`";
			return {};
		}

		float value = 0.0f;
		if( !parseNumber( words.back(), value ) )
		{
			error = path + ":" + std::to_string( lineNumber ) + ": '" + words.back() + "' is not a number (cues take an option's index)";
			return {};
		}
		words.pop_back();
		std::string name = words.front();
		for( size_t i = 1; i < words.size(); ++i )
			name += " " + words[ i ];

		tracks[ name ].emplace_back( frame, value );
	}

	for( auto& entry : tracks )
		std::sort( entry.second.begin(), entry.second.end() );
	return tracks;
}

float valueAt( const Track& track, int frame )
{
	if( track.empty() )
		return 0.0f;
	if( frame <= track.front().first )
		return track.front().second;
	if( frame >= track.back().first )
		return track.back().second;
	for( size_t i = 0; i + 1 < track.size(); ++i )
	{
		const auto& a = track[ i ];
		const auto& b = track[ i + 1 ];
		if( frame >= a.first && frame <= b.first )
		{
			if( b.first == a.first )
				return b.second;
			const float t = static_cast< float >( frame - a.first ) / static_cast< float >( b.first - a.first );
			return a.second + ( b.second - a.second ) * t;
		}
	}
	return track.back().second;
}

//---------------------------------------------------------------------------
// The card, for the Over effect: a dusk gradient with a few bright stripes,
// so a reel symbol made of the clip has something to show.
//---------------------------------------------------------------------------
Floats buildCard( int width, int height )
{
	Floats card( static_cast< size_t >( width ) * height * 4 );
	for( int y = 0; y < height; ++y )
		for( int x = 0; x < width; ++x )
		{
			const double u = ( x + 0.5 ) / width, v = ( y + 0.5 ) / height;
			float* o       = &card[ ( static_cast< size_t >( y ) * width + x ) * 4 ];
			const bool stripe = static_cast< int >( std::floor( u * 12.0 + v * 3.0 ) ) % 3 == 0;
			o[ 0 ] = static_cast< float >( 0.15 + 0.5 * v + ( stripe ? 0.25 : 0.0 ) );
			o[ 1 ] = static_cast< float >( 0.10 + 0.25 * u );
			o[ 2 ] = static_cast< float >( 0.35 + 0.4 * ( 1.0 - v ) );
			o[ 3 ] = 1.0f;
		}
	return card;
}

GLuint makeTexture( int width, int height, const float* pixels )
{
	GLuint texture = 0;
	glGenTextures( 1, &texture );
	glBindTexture( GL_TEXTURE_2D, texture );
	glTexImage2D( GL_TEXTURE_2D, 0, GL_RGBA32F, width, height, 0, GL_RGBA, GL_FLOAT, pixels );
	glTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST );
	glTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST );
	glTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE );
	glTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE );
	glBindTexture( GL_TEXTURE_2D, 0 );
	return texture;
}

//---------------------------------------------------------------------------
// A rig: the real plugin, a float output framebuffer, a synthetic 60 fps clock.
//---------------------------------------------------------------------------
struct Rig
{
	JackpotPlugin plugin;
	int width = 0, height = 0;
	GLuint sourceTexture = 0, outputTexture = 0, outputFBO = 0;
	int frame            = 0;
	double fps           = 60.0;
	double clockOffset   = 0.0;
	/// Draws per instant, at the same host time: Resolume draws each instant
	/// two or more times (output, preview, thumbnails). --repeat N.
	int repeats = 1;
	/// SetTime in milliseconds, as Resolume sends them, on a large base, and
	/// the unit left for the plugin to vote on against a wall clock the rig
	/// drives (each frame's first draw on the frame, its repeats 0.3 ms after
	/// one another). Otherwise the rig sends seconds and forces the unit.
	/// --host-ms.
	bool hostMilliseconds = false;

	ProcessOpenGLStruct process    = {};
	FFGLTextureStruct inputStruct  = {};
	FFGLTextureStruct* inputs[ 1 ] = { nullptr };

	explicit Rig( bool effect = false ) : plugin( effect )
	{
		plugin.SetSynchronousForTest( true );
	}

	~Rig()
	{
		plugin.DeInitGL();
		if( outputFBO )
			glDeleteFramebuffers( 1, &outputFBO );
		if( outputTexture )
			glDeleteTextures( 1, &outputTexture );
		if( sourceTexture )
			glDeleteTextures( 1, &sourceTexture );
	}

	/// `afterInitGL`, if given, runs straight after the plugin's InitGL, before
	/// the rig touches any GL state of its own (`--glstate`).
	bool Init( int w, int h, const Floats* picture = nullptr, const std::function< void() >& afterInitGL = {} )
	{
		width  = w;
		height = h;
		FFGLViewportStruct viewport = {};
		viewport.width              = static_cast< FFUInt32 >( width );
		viewport.height             = static_cast< FFUInt32 >( height );
		const FFResult initialised  = plugin.InitGL( &viewport );
		if( afterInitGL )
			afterInitGL();
		if( initialised != FF_SUCCESS )
		{
			std::fprintf( stderr, "InitGL failed -- see ~/Library/Logs/jackpot for why\n" );
			return false;
		}
		plugin.SetClockScaleForTest( hostMilliseconds ? 0.0 : 1.0 );

		outputTexture = makeTexture( width, height, nullptr );
		glGenFramebuffers( 1, &outputFBO );
		glBindFramebuffer( GL_FRAMEBUFFER, outputFBO );
		glFramebufferTexture2D( GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, outputTexture, 0 );
		if( glCheckFramebufferStatus( GL_FRAMEBUFFER ) != GL_FRAMEBUFFER_COMPLETE )
			return false;

		process.HostFBO = outputFBO;
		if( plugin.IsEffect() )
		{
			const Floats card = picture ? *picture : buildCard( width, height );
			sourceTexture     = makeTexture( width, height, card.data() );
			inputStruct.Width = inputStruct.HardwareWidth = static_cast< FFUInt32 >( width );
			inputStruct.Height = inputStruct.HardwareHeight = static_cast< FFUInt32 >( height );
			inputStruct.Handle                              = sourceTexture;
			inputs[ 0 ]                                     = &inputStruct;
			process.numInputTextures                        = 1;
			process.inputTextures                           = inputs;
		}
		return true;
	}

	/// A new frame size: the output buffer reallocated, the plugin told by the
	/// viewport it is drawn into (a source) or the input's size (an effect).
	void Resize( int w, int h )
	{
		width  = w;
		height = h;
		glDeleteFramebuffers( 1, &outputFBO );
		glDeleteTextures( 1, &outputTexture );
		outputTexture = makeTexture( width, height, nullptr );
		glGenFramebuffers( 1, &outputFBO );
		glBindFramebuffer( GL_FRAMEBUFFER, outputFBO );
		glFramebufferTexture2D( GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, outputTexture, 0 );
		process.HostFBO = outputFBO;
		if( plugin.IsEffect() )
		{
			glDeleteTextures( 1, &sourceTexture );
			const Floats card = buildCard( width, height );
			sourceTexture     = makeTexture( width, height, card.data() );
			inputStruct.Width = inputStruct.HardwareWidth = static_cast< FFUInt32 >( width );
			inputStruct.Height = inputStruct.HardwareHeight = static_cast< FFUInt32 >( height );
			inputStruct.Handle = sourceTexture;
		}
	}

	void Upload( const Floats& picture )
	{
		glBindTexture( GL_TEXTURE_2D, sourceTexture );
		glTexSubImage2D( GL_TEXTURE_2D, 0, 0, 0, width, height, GL_RGBA, GL_FLOAT, picture.data() );
		glBindTexture( GL_TEXTURE_2D, 0 );
	}

	void Set( unsigned int id, float value )
	{
		plugin.SetFloatParameter( id, value );
	}

	void Press( unsigned int id )
	{
		plugin.SetFloatParameter( id, 1.0f );
		plugin.SetFloatParameter( id, 0.0f );
	}

	bool Render( int frames = 1 )
	{
		for( int i = 0; i < frames; ++i )
		{
			const double seconds = clockOffset + static_cast< double >( frame ) / fps;
			++frame;
			for( int r = 0; r < std::max( repeats, 1 ); ++r )
			{
				if( hostMilliseconds )
				{
					plugin.SetWallClockForTest( seconds + r * 0.0003 );
					plugin.SetTime( ( 88113.55 + seconds ) * 1000.0 );
				}
				else
					plugin.SetTime( seconds );
				glBindFramebuffer( GL_FRAMEBUFFER, outputFBO );
				glViewport( 0, 0, width, height );
				glClearColor( 0.0f, 0.0f, 0.0f, 0.0f );
				glClear( GL_COLOR_BUFFER_BIT );
				if( plugin.ProcessOpenGL( &process ) != FF_SUCCESS )
				{
					std::fprintf( stderr, "ProcessOpenGL failed\n" );
					return false;
				}
			}
		}
		return true;
	}

	/// Press Play and play the game through to rest, plus `after` frames.
	bool PlayToRest( int after = 2 )
	{
		Press( PT_PLAY );
		if( !Render( 1 ) )
			return false;
		const int frames = static_cast< int >( std::ceil( plugin.CurrentPlay().Clock().duration * fps ) ) + after;
		return Render( frames );
	}

	Floats Output() const
	{
		Floats pixels( static_cast< size_t >( width ) * height * 4 );
		glBindFramebuffer( GL_FRAMEBUFFER, outputFBO );
		glPixelStorei( GL_PACK_ALIGNMENT, 1 );
		glReadPixels( 0, 0, width, height, GL_RGBA, GL_FLOAT, pixels.data() );
		return pixels;
	}
};

//---------------------------------------------------------------------------
// Parameters by display name.
//---------------------------------------------------------------------------
struct NamedParameter
{
	std::string name;
	unsigned int index;
	float value;
	std::string kind;
};

std::vector< NamedParameter > listParameters( JackpotPlugin& plugin )
{
	std::vector< NamedParameter > list;
	for( unsigned int i = 0; i < plugin.ParamCount(); ++i )
	{
		const char* const name = plugin.GetParamName( i );
		list.push_back( NamedParameter { name ? name : "?", i, plugin.GetFloatParameter( i ),
		                                 kindName( plugin.GetParamType( i ) ) } );
	}
	return list;
}

/// What a host sets an option to when its element `e` is chosen.
float elementValue( JackpotPlugin& plugin, unsigned int index, unsigned int e )
{
	const FFMixed bits = plugin.GetParamElementDefault( index, e );
	float value        = 0.0f;
	std::memcpy( &value, &bits.UIntValue, sizeof value );
	return value;
}

/// A number as --set and a cue sheet take it, as a host would send it: an
/// option's number is its index, sent as that element's value.
float hostValue( JackpotPlugin& plugin, unsigned int index, float number )
{
	if( plugin.GetParamType( index ) != FF_TYPE_OPTION )
		return number;
	const int count = static_cast< int >( plugin.GetNumParamElements( index ) );
	return elementValue( plugin, index, static_cast< unsigned int >( OptionIndex( number, count ) ) );
}

bool applySetting( JackpotPlugin& plugin, const std::string& assignment, std::string& error )
{
	const size_t equals = assignment.find( '=' );
	if( equals == std::string::npos )
	{
		error = "expected Name=Value";
		return false;
	}
	const std::string name  = assignment.substr( 0, equals );
	const std::string value = assignment.substr( equals + 1 );
	for( const NamedParameter& parameter : listParameters( plugin ) )
		if( parameter.name == name )
		{
			if( parameter.kind == "text" || parameter.kind == "file" )
			{
				plugin.SetTextParameter( parameter.index, value.c_str() );
				return true;
			}
			float number = 0.0f;
			if( parameter.kind == "option" )
			{
				//An option by its name or its index, set to that element's value
				//as a host sets it. Every option's values are its indices but
				//Font's, which come from the family names (FontValue).
				if( parseNumber( value, number ) )
				{
					plugin.SetFloatParameter( parameter.index, hostValue( plugin, parameter.index, number ) );
					return true;
				}
				for( unsigned int e = 0; e < plugin.GetNumParamElements( parameter.index ); ++e )
				{
					const char* const element = plugin.GetParamElementName( parameter.index, e );
					if( element != nullptr && value == element )
					{
						plugin.SetFloatParameter( parameter.index, elementValue( plugin, parameter.index, e ) );
						return true;
					}
				}
				error = "'" + value + "' is not one of " + name + "'s options";
				return false;
			}
			if( !parseNumber( value, number ) )
			{
				error = "'" + value + "' is not a number";
				return false;
			}
			plugin.SetFloatParameter( parameter.index, number );
			return true;
		}
	error = "no parameter called '" + name + "'";
	return false;
}

/// --pipe and --film. Raw RGBA, top row first, on the synthetic 60 fps clock.
int runPipe( bool effect, int width, int height, const std::string& scriptPath, int filmFrames,
             const std::vector< std::string >& settings, const std::vector< int >& plays, int repeats, bool hostMilliseconds )
{
	Rig rig( effect );
	rig.repeats          = repeats;
	rig.hostMilliseconds = hostMilliseconds;
	if( !rig.Init( width, height ) )
		return 1;
	for( const std::string& setting : settings )
	{
		std::string error;
		if( !applySetting( rig.plugin, setting, error ) )
		{
			std::fprintf( stderr, "--set %s: %s\n", setting.c_str(), error.c_str() );
			return 2;
		}
	}

	//A misspelt cue that silently did nothing would film a take that looks
	//deliberate and is wrong: refuse any name that is not a parameter.
	std::map< unsigned int, Track > automation;
	if( !scriptPath.empty() )
	{
		std::string error;
		const std::map< std::string, Track > tracks = loadScript( scriptPath, error );
		if( !error.empty() )
		{
			std::fprintf( stderr, "%s\n", error.c_str() );
			return 2;
		}
		const std::vector< NamedParameter > known = listParameters( rig.plugin );
		for( const auto& entry : tracks )
		{
			bool found = false;
			for( const NamedParameter& parameter : known )
				if( parameter.name == entry.first )
				{
					automation[ parameter.index ] = entry.second;
					found                         = true;
				}
			if( !found )
			{
				std::fprintf( stderr, "script names '%s', which is not a parameter (try --list)\n", entry.first.c_str() );
				return 2;
			}
		}
	}

	std::vector< unsigned char > in( static_cast< size_t >( width ) * height * 4 );
	Floats picture( in.size() );
	for( int index = 0; filmFrames < 0 || index < filmFrames; ++index )
	{
		if( filmFrames < 0 )
		{
			size_t filled = 0;
			while( filled < in.size() )
			{
				const ssize_t got = read( STDIN_FILENO, in.data() + filled, in.size() - filled );
				if( got <= 0 )
					break;
				filled += static_cast< size_t >( got );
			}
			if( filled < in.size() )
				break;
			for( int y = 0; y < height; ++y )
				for( int x = 0; x < width * 4; ++x )
					picture[ static_cast< size_t >( height - 1 - y ) * width * 4 + x ] =
						in[ static_cast< size_t >( y ) * width * 4 + x ] / 255.0f;
			if( effect )
				rig.Upload( picture );
		}

		for( const auto& track : automation )
			rig.plugin.SetFloatParameter( track.first, hostValue( rig.plugin, track.first, valueAt( track.second, index ) ) );
		if( std::find( plays.begin(), plays.end(), index ) != plays.end() )
			rig.Press( PT_PLAY );
		if( !rig.Render( 1 ) )
			return 1;

		const Floats out = rig.Output();
		std::vector< unsigned char > bytes( in.size() );
		for( int y = 0; y < height; ++y )
			for( int x = 0; x < width * 4; ++x )
				bytes[ static_cast< size_t >( y ) * width * 4 + x ] = static_cast< unsigned char >( std::lround(
					std::clamp( out[ static_cast< size_t >( height - 1 - y ) * width * 4 + x ], 0.0f, 1.0f ) * 255.0f ) );
		size_t written = 0;
		while( written < bytes.size() )
		{
			const ssize_t put = write( STDOUT_FILENO, bytes.data() + written, bytes.size() - written );
			//The reader has gone. SIGPIPE is ignored in main(), so this is EPIPE
			//and not a silent 141: say so and stop.
			if( put <= 0 )
			{
				std::fprintf( stderr, "stdout closed at frame %d\n", index );
				return 1;
			}
			written += static_cast< size_t >( put );
		}
	}
	return 0;
}

//===========================================================================
// The checks.
//
// Each takes a Perturb. With every field at its default the check scores the
// plugin; `--negative` sets one field at a time to a deliberately wrong model
// and requires the check to FAIL.
//===========================================================================
struct Perturb
{
	bool uniformVirtual      = false;///< --nearmiss: a virtual reel with no weighting
	bool reelOffset          = false;///< --slots-readback: the reels drawn one stop on
	bool noBlur              = false;///< --blur: score the picture against the shutter-closed reference
	bool noShift             = false;///< --roulette, --roulette-readback, --wheel: never turn the paint
	bool fretsSeeShift       = false;///< --roulette: the frets moved half a pocket (the physics sees it)
	bool pegsSeeShift        = false;///< --wheel: the pegs turned half a segment
	bool biasedDraw          = false;///< chi-squares: Random draws Below( n - 1 )
	bool noWarp              = false;///< --duration: play at 1x
	bool superBounce         = false;///< --shower: restitution 1.3
	bool noDrag              = false;///< --shower: the piece falls without its drag
	bool noGyro              = false;///< --shower: the tumble without its gyroscopic term
	bool ballInertia         = false;///< --shower: a disc with a ball's moments of inertia
	bool noAgeing            = false;///< --pile: nothing fades for its age or a full pool
	bool noEdgeCull          = false;///< --pile: the table runs on for ever in z
	bool noRebuild           = false;///< --pile: the height field only ever rises
	bool identitySymmetry    = false;///< --craps: S = I
	bool identityPermutation = false;///< --lottery: the balls painted as numbered
	bool defaultsShifted     = false;///< --defaults: expect Roulette
	bool determinismSeeds    = false;///< --determinism: expect seeds 3 and 4 to agree
	bool widenBytes          = false;///< --wheel-file: the path widened byte by byte (a narrow fopen)
	bool keepBomAndCr        = false;///< --wheel-file: the BOM and CR kept as text, LF the only line end
	bool noMarkers           = false;///< --wheel-file: a leading * or % is just a character
	bool sattolo             = false;///< --wheel-draw: the shuffle's j drawn below i, not i + 1
	bool drawPerSpin         = false;///< --wheel-draw: the Random lines drawn again every play
	bool markedWinAny        = false;///< --wheel-custom: every segment of a file wins
	bool onePegPerSegment    = false;///< --wheel-custom: P = N pegs, not about 54
	bool noLabelShrink       = false;///< --wheel-geometry: every label at its largest
	bool segmentsOffByOne    = false;///< --wheel-geometry: the shader told one segment more
	bool faceSwapAtOnce      = false;///< --wheel-draw: a new wheel painted the moment a spin ends, before its result
	bool alwaysReread        = false;///< --wheel-file: the file read again whenever its path is set
};

using CheckFn = int ( * )( const Perturb& );
struct CheckEntry
{
	const char* flag;
	CheckFn run;
};

//---------------------------------------------------------------------------
// Shared helpers.
//---------------------------------------------------------------------------
constexpr double kFrame = 1.0 / 60.0;

/// The chi-square critical value for `dof` degrees of freedom at p = 0.001
/// (Wilson-Hilferty; within 1% of the tables from 5 degrees up).
double chiSquareCritical( int dof )
{
	const double z = 3.0902;
	const double k = static_cast< double >( dof );
	const double a = 2.0 / ( 9.0 * k );
	return k * std::pow( 1.0 - a + z * std::sqrt( a ), 3.0 );
}

double chiSquare( const std::vector< long >& counts, const std::vector< double >& expected )
{
	double chi = 0.0;
	for( size_t i = 0; i < counts.size(); ++i )
		chi += ( counts[ i ] - expected[ i ] ) * ( counts[ i ] - expected[ i ] ) / std::max( expected[ i ], 1e-12 );
	return chi;
}

int wrapStop( double s )
{
	const long k = std::lround( s );
	return static_cast< int >( ( ( k % slots::kStops ) + slots::kStops ) % slots::kStops );
}

double wrapAngle( double a )
{
	a = std::fmod( a, 2.0 * kPi );
	return a < 0.0 ? a + 2.0 * kPi : a;
}

const char* resultName( Result r )
{
	static const char* const names[] = { "Random", "Win", "Jackpot", "Near Miss", "Lose", "Fixed" };
	return names[ static_cast< int >( r ) ];
}

/// A number written in the shipped shader text after `marker` -- for the one
/// or two constants a check needs that exist only in the GLSL.
double shaderConstant( const char* program, const std::string& marker )
{
	for( const shaders::Program& p : shaders::Programs() )
		if( std::string( p.name ) == program )
		{
			const size_t at = p.fragment.find( marker );
			if( at != std::string::npos )
				return std::strtod( p.fragment.c_str() + at + marker.size(), nullptr );
		}
	return std::nan( "" );
}

//---------------------------------------------------------------------------
// Wheel files (jackpot#1).
//---------------------------------------------------------------------------
std::string fixturePath( const std::string& name )
{
	return std::string( JACKPOT_SOURCE_DIR ) + "/tools/fixtures/" + name;
}

/// A directory of this run's own, for the files the checks write; emptied
/// and removed at exit.
std::vector< std::string >& scratchFiles()
{
	static std::vector< std::string > files;
	return files;
}

const std::string& scratchDir()
{
	static std::string dir;
	if( dir.empty() )
	{
		const char* tmp     = std::getenv( "TMPDIR" );
		std::string pattern = std::string( tmp != nullptr && tmp[ 0 ] != '\0' ? tmp : "/tmp" ) + "/jptest-wheel-XXXXXX";
		std::vector< char > buffer( pattern.begin(), pattern.end() );
		buffer.push_back( '\0' );
		dir = mkdtemp( buffer.data() ) != nullptr ? std::string( buffer.data() ) : std::string( "/tmp" );
		std::atexit( [] {
			for( const std::string& f : scratchFiles() )
				std::remove( f.c_str() );
			rmdir( scratchDir().c_str() );
		} );
	}
	return dir;
}

std::string writeScratch( const std::string& name, const std::string& bytes )
{
	const std::string path = scratchDir() + "/" + name;
	std::ofstream out( path, std::ios::binary | std::ios::trunc );
	out.write( bytes.data(), static_cast< std::streamsize >( bytes.size() ) );
	if( std::find( scratchFiles().begin(), scratchFiles().end(), path ) == scratchFiles().end() )
		scratchFiles().push_back( path );
	return path;
}

std::string readBytes( const std::string& path )
{
	std::ifstream in( path, std::ios::binary );
	return std::string( std::istreambuf_iterator< char >( in ), std::istreambuf_iterator< char >() );
}

/// A file's values, one "line mark label" each (mark '*', '%' or ' '; a reel
/// symbol as #n), for comparing with what a reader should have made of it.
std::string describeEntries( const wheel::FileContents& c )
{
	std::string s;
	for( const wheel::Entry& e : c.entries )
		s += std::to_string( e.line ) + ( e.mark == wheel::Mark::Jackpot ? "*" : e.mark == wheel::Mark::Joker ? "%" : " " )
		     + ( e.symbol != 0 ? "#" + std::to_string( e.symbol ) : e.label ) + "|";
	return s;
}

wheel::FileContents parseBytes( const std::string& bytes, const wheel::ReadTestFlags& flags, bool& ok, std::string& why )
{
	wheel::FileContents c;
	ok = wheel::ReadWheelText( reinterpret_cast< const unsigned char* >( bytes.data() ), bytes.size(), c, why, flags );
	return c;
}

/// `count` values "P1".."Pn" (or with a suffix), the first one marked '*'.
std::string numberedValues( int count, const std::string& suffix = "" )
{
	std::string s;
	for( int i = 1; i <= count; ++i )
		s += ( i == 1 ? "*P" : "P" ) + std::to_string( i ) + suffix + "\n";
	return s;
}

wheel::FileContents contentsOf( const std::string& bytes )
{
	bool ok = false;
	std::string why;
	return parseBytes( bytes, {}, ok, why );
}

std::vector< std::string > faceLabels( const wheel::Face& f )
{
	std::vector< std::string > out;
	for( const wheel::Segment& s : f.segment )
		out.push_back( std::to_string( s.line ) + ":" + s.label );
	return out;
}

std::vector< int > faceLines( const wheel::Face& f )
{
	std::vector< int > out;
	for( const wheel::Segment& s : f.segment )
		out.push_back( s.line );
	return out;
}


//===========================================================================
// --slots: the stops drawn are on the payline at rest; Result is honoured;
// the pay table agrees with README's; the reels stop in order.
//===========================================================================
int runSlots( const Perturb& )
{
	std::printf( "\n=== slots: every Result, 3 and 5 reels, two symbol sets, many seeds\n" );
	const Result kinds[] = { Result::Random, Result::Win, Result::Jackpot, Result::NearMiss, Result::Lose, Result::Fixed };
	for( SymbolSet set : { SymbolSet::Fruit, SymbolSet::SevensAndBars } )
		for( int reels : { 3, 5 } )
		{
			int plays = 0, offLine = 0, notIntegral = 0, wrongResult = 0, order = 0, stillBefore = 0;
			for( Result kind : kinds )
				for( int fixed = 0; fixed <= ( kind == Result::Fixed ? 11 : 0 ); ++fixed )
					for( uint32_t seed = 1; seed <= 24; ++seed )
					{
						slots::Request r;
						r.set      = set;
						r.reels    = reels;
						r.result   = kind;
						r.fixed    = fixed;
						r.seed     = seed;
						r.play     = seed * 7u;
						r.duration = 2.0 + ( seed % 5 );
						r.damping  = 0.2 + 0.03 * ( seed % 20 );
						for( int i = 0; i < slots::kMaxReels; ++i )
							r.from[ static_cast< size_t >( i ) ] = static_cast< double >( ( seed * 5u + static_cast< uint32_t >( i ) * 3u ) % slots::kStops );
						const slots::Plan p = slots::MakePlan( r );
						++plays;
						const double D = p.playback.duration;
						int stops[ slots::kMaxReels ] = {};
						for( int i = 0; i < reels; ++i )
						{
							const double at = p.Position( i, D );
							notIntegral += std::fabs( at - std::round( at ) ) > 1e-9 ? 1 : 0;
							stops[ i ] = wrapStop( at );
							offLine += stops[ i ] != p.stops[ static_cast< size_t >( i ) ] ? 1 : 0;
							const slots::ReelMotion& m = p.reels[ static_cast< size_t >( i ) ];
							if( i + 1 < reels && !( m.restAt < p.reels[ static_cast< size_t >( i + 1 ) ].restAt ) )
								++order;
							if( i == reels - 1 && std::fabs( m.restAt - D ) > 1e-12 )
								++order;
							stillBefore += std::fabs( p.Position( i, m.restAt - kFrame ) - m.target ) > 0.0 ? 0 : 1;
						}
						const int pays = slots::Pays( set, reels, stops );
						const bool jackpot = slots::IsJackpot( set, reels, stops );
						const bool near    = slots::IsNearMiss( set, reels, stops );
						bool ok            = pays == p.outcome.payout;
						switch( kind )
						{
						case Result::Win: ok = ok && pays > 0 && !jackpot; break;
						case Result::Jackpot: ok = ok && jackpot; break;
						case Result::NearMiss: ok = ok && near; break;
						case Result::Lose: ok = ok && pays == 0 && !near; break;
						case Result::Fixed:
						{
							int want = std::min( fixed, static_cast< int >( slots::Diamond ) );
							for( int i = 0; i < reels; ++i )
							{
								const auto& strip = slots::Reels( set )[ static_cast< size_t >( i ) ].symbol;
								const bool has    = std::find( strip.begin(), strip.end(), want ) != strip.end();
								ok = ok && ( !has || strip[ static_cast< size_t >( stops[ i ] ) ] == want );
							}
							break;
						}
						default: break;
						}
						wrongResult += ok ? 0 : 1;
					}
			const char* name = set == SymbolSet::Fruit ? "Fruit" : "Sevens and Bars";
			Check( offLine == 0 && notIntegral == 0, fmt( "%s, %d reels: %d plays, every reel at rest exactly on its drawn stop (off %d, between stops %d)", name, reels, plays, offLine, notIntegral ) );
			Check( wrongResult == 0, fmt( "%s, %d reels: Win, Jackpot, Near Miss, Lose and Fixed as asked, payout as the table (%d wrong)", name, reels, wrongResult ) );
			Check( order == 0 && stillBefore == 0, fmt( "%s, %d reels: reels stop left to right, the last at Spin Time, each still moving a frame before (%d, %d wrong)", name, reels, order, stillBefore ) );
		}

	//The pay table, by hand from README "Results" (Fruit strips: reel 1 has a
	//cherry at stop 2 and a bell at 8; reel 2 a cherry at 6, a bell at 4; reel
	//3 a bell at 6. Sevens and Bars: stop 2 is BAR, 2BAR, BAR on reels 1-3).
	struct Case
	{
		SymbolSet set;
		int reels;
		std::array< int, 5 > stops;
		int pays;
		const char* what;
	};
	const Case cases[] = {
		{ SymbolSet::Fruit, 3, { 0, 0, 0, 0, 0 }, 200, "three sevens" },
		{ SymbolSet::Fruit, 5, { 0, 0, 0, 0, 0 }, 4000, "five sevens (x20)" },
		{ SymbolSet::Fruit, 5, { 0, 0, 0, 0, 1 }, 800, "four sevens (x4)" },
		{ SymbolSet::Fruit, 3, { 2, 1, 1, 0, 0 }, 2, "a cherry on reel 1" },
		{ SymbolSet::Fruit, 3, { 2, 6, 1, 0, 0 }, 5, "cherries on reels 1 and 2" },
		{ SymbolSet::Fruit, 3, { 8, 4, 6, 0, 0 }, 18, "three bells" },
		{ SymbolSet::Fruit, 3, { 1, 1, 1, 0, 0 }, 0, "three blanks" },
		{ SymbolSet::SevensAndBars, 3, { 2, 2, 2, 0, 0 }, 10, "BAR 2BAR BAR: any bars" },
	};
	int wrong = 0;
	for( const Case& c : cases )
	{
		const int got = slots::Pays( c.set, c.reels, c.stops.data() );
		if( got != c.pays )
		{
			std::printf( "        %s pays %d, README says %d\n", c.what, got, c.pays );
			++wrong;
		}
	}
	Check( wrong == 0, fmt( "the pay table: %zu hand-worked lines from README agree (%d wrong)", sizeof( cases ) / sizeof( cases[ 0 ] ), wrong ) );
	return Verdict();
}

//===========================================================================
// --nearmiss: the virtual reel's near-miss rate against the table's exact
// value, and against the physical strip's.
//===========================================================================
int runNearMiss( const Perturb& perturb )
{
	std::printf( "\n=== near miss: the virtual reel (Telnaes) against the physical strip, reel 3, 400000 pulls each\n" );
	const long M = 400000;
	const slots::Reel& reel = slots::Reels( SymbolSet::Fruit )[ 2 ];
	const int seven = reel.seven;
	const int above = ( seven + 1 ) % slots::kStops, below = ( seven + slots::kStops - 1 ) % slots::kStops;
	double ratio[ 2 ] = {};
	for( int strip = 0; strip < 2; ++strip )
	{
		slots::Request r;
		r.set            = SymbolSet::Fruit;
		r.reels          = 3;
		r.result         = Result::Random;
		r.strip          = strip == 0 ? Strip::Virtual : Strip::Physical;
		r.seed           = 11;
		r.uniformVirtual = perturb.uniformVirtual;
		long sevens = 0, beside = 0;
		for( long k = 0; k < M; ++k )
		{
			r.play = static_cast< uint32_t >( k );
			const int s = slots::DrawStops( r )[ 2 ];
			sevens += s == seven ? 1 : 0;
			beside += ( s == above || s == below ) ? 1 : 0;
		}
		const double p7 = strip == 0 ? reel.weight[ static_cast< size_t >( seven ) ] / 64.0 : 1.0 / slots::kStops;
		const double pb = strip == 0 ? ( reel.weight[ static_cast< size_t >( above ) ] + reel.weight[ static_cast< size_t >( below ) ] ) / 64.0 : 2.0 / slots::kStops;
		const double m7 = static_cast< double >( sevens ) / M, mb = static_cast< double >( beside ) / M;
		const double s7 = std::sqrt( p7 * ( 1 - p7 ) / M ), sb = std::sqrt( pb * ( 1 - pb ) / M );
		const char* name = strip == 0 ? "Virtual " : "Physical";
		Check( std::fabs( m7 - p7 ) < 4.0 * s7 && std::fabs( mb - pb ) < 4.0 * sb,
		       fmt( "%s: the seven on the line %.5f (table %.5f), a blank beside it %.5f (table %.5f), each within 4 sigma", name, m7, p7, mb, pb ) );
		ratio[ strip ] = mb / std::max( m7, 1e-12 );
	}
	//What the near miss IS: the seven sailing past just off the line, against
	//landing on it. A fair strip shows it twice as often; Telnaes's twelve times.
	Check( ratio[ 0 ] > 3.0 * ratio[ 1 ], fmt( "near misses per jackpot seven, per reel: Virtual %.1f, Physical %.1f (the virtual reel's must be over 3x)", ratio[ 0 ], ratio[ 1 ] ) );
	{
		const auto& reels = slots::Reels( SymbolSet::Fruit );
		auto w = [ & ]( int reelIndex, int stop ) { return reels[ static_cast< size_t >( reelIndex ) ].weight[ static_cast< size_t >( ( stop + slots::kStops ) % slots::kStops ) ] / 64.0; };
		const double virtualNear = w( 0, 0 ) * w( 1, 0 ) * ( w( 2, 1 ) + w( 2, -1 ) ), virtualJack = w( 0, 0 ) * w( 1, 0 ) * w( 2, 0 );
		std::printf( "        three reels, from the table: near miss %.3g a pull and jackpot %.3g (Virtual); %.3g and %.3g (Physical)\n", virtualNear,
		             virtualJack, 2.0 / std::pow( 22.0, 3.0 ), 1.0 / std::pow( 22.0, 3.0 ) );
	}
	return Verdict();
}

//===========================================================================
// The slot machine read out of the picture. The reel geometry below is the
// ONE transcription of kSlots's window (Shaders.cpp): where reel i's window
// is, and how a row of it maps to a stop on the drum.
//===========================================================================
struct ReelWindow
{
	int reels   = 3;
	double zoom = 1.0;
	int width = 0, height = 0;

	double W() const { return reels == 5 ? 0.44 : 0.30; }
	double Wi() const { return W() - 0.045; }
	double ReelWidth() const { return ( 2.0 * Wi() - ( reels + 1 ) * 0.008 ) / reels; }
	/// The pixel at reel-local (x across -1..1, y up -1..1 of the window).
	void Pixel( int reel, double lx, double ly, int& px, int& py ) const
	{
		const double rw = ReelWidth();
		const double xc = -Wi() + 0.008 + 0.5 * rw + reel * ( rw + 0.008 );
		const double qx = xc + lx * 0.5 * rw, qy = 0.06 + ly * 0.145;
		const double cx = qx - 0.035, cy = qy;//q = p - ( -0.035, 0 )
		px = static_cast< int >( std::floor( cx * height * zoom + 0.5 * width ) );
		py = static_cast< int >( std::floor( cy * height * zoom + 0.5 * height ) );
	}
	/// The drum's coordinate at window row ly, in stops from the payline, and
	/// the tile's horizontal coordinate at lx.
	void Drum( double lx, double ly, double& du, double& tx ) const
	{
		const double pitch = 2.0 * kPi / slots::kStops, phiMax = 1.5 * pitch;
		const double phi   = std::asin( std::clamp( ly * std::sin( phiMax ), -1.0, 1.0 ) );
		const double arc   = 0.145 / std::sin( phiMax ) * pitch;
		du                 = phi / pitch;
		tx                 = 0.5 + lx * 0.5 * ReelWidth() / ( arc * 0.9 );
	}
};

/// The display colour the flat shader draws for stop position s (drum
/// coordinate u = s + du), integrated over [a, b] with `taps` samples, the
/// atlas read nearest.
void reelColour( const SymbolAtlas& atlas, const slots::Reel& reel, double a, double b, int taps, double du, double tx, double out[ 3 ] )
{
	const double paper[ 3 ] = { std::pow( 0.96, 2.2 ), std::pow( 0.94, 2.2 ), std::pow( 0.88, 2.2 ) };
	double sum[ 3 ]         = {};
	for( int j = 0; j < taps; ++j )
	{
		const double s = a + ( b - a ) * ( j + 0.5 ) / taps;
		const double u = s + du;
		const double k = std::floor( u + 0.5 );
		const double f = u - k;
		const int stop = ( ( static_cast< int >( k ) % slots::kStops ) + slots::kStops ) % slots::kStops;
		const int sym  = reel.symbol[ static_cast< size_t >( stop ) ];
		const double ty = 0.5 + f / 0.9;
		double ink[ 4 ] = {};
		if( sym > 0 && tx >= 0.0 && tx <= 1.0 && ty >= 0.0 && ty <= 1.0 )
			atlas.At( sym, std::clamp( tx, 0.004, 0.996 ), std::clamp( ty, 0.004, 0.996 ), ink );
		for( int c = 0; c < 3; ++c )
		{
			const double straight = ink[ 3 ] > 0.0 ? ink[ c ] / ink[ 3 ] : 0.0;
			sum[ c ] += std::pow( straight, 2.2 ) * ink[ 3 ] + paper[ c ] * ( 1.0 - ink[ 3 ] );
		}
	}
	for( int c = 0; c < 3; ++c )
		out[ c ] = std::pow( sum[ c ] / taps, 1.0 / 2.2 );
}

void setGame( Rig& rig, Game game )
{
	rig.Set( PT_GAME, static_cast< float >( game ) );
}

//===========================================================================
// --blur: the strip integrated over the shutter's travel.
//===========================================================================
int runBlur( const Perturb& perturb )
{
	std::printf( "\n=== blur: the reels are the strip integrated over the shutter, sharp at rest\n" );
	for( const auto& size : { std::pair< int, int > { 640, 360 }, std::pair< int, int > { 320, 180 } } )
	{
		Rig rig;
		if( !rig.Init( size.first, size.second ) )
			return 1;
		rig.plugin.SetFlatForTest( 1 );
		rig.Set( PT_SPIN_TIME, ParamFromSpinTime( 6.0 ) );
		rig.Set( PT_BLUR, 1.0f );
		rig.Set( PT_LIGHTS, 0.0f );
		rig.Press( PT_PLAY );
		rig.Render( 1 );
		rig.Render( 89 );//1.5 s: every reel at its run
		ReelWindow win;
		win.reels  = 3;
		win.zoom   = ZoomFromParam( rig.plugin.GetFloatParameter( PT_ZOOM ) );
		win.width  = rig.width;
		win.height = rig.height;
		const slots::Plan& plan = rig.plugin.CurrentPlay().slots;
		const SymbolAtlas& atlas = rig.plugin.CurrentSymbols();
		auto score = [ & ]( const Floats& img, double t, double shutter, double& errSharp, double& errBlur, double& travel ) {
			errSharp = errBlur = 0.0;
			int n = 0;
			travel = 0.0;
			for( int i = 0; i < 3; ++i )
			{
				const double b = plan.Position( i, t ), a = plan.Position( i, t - shutter );
				travel        = std::max( travel, std::fabs( b - a ) );
				const slots::Reel& reel = slots::Reels( SymbolSet::Fruit )[ static_cast< size_t >( i ) ];
				for( double ly = -0.8; ly <= 0.8; ly += 0.02 )
					for( double lx : { -0.3, 0.0, 0.3 } )
					{
						int px = 0, py = 0;
						win.Pixel( i, lx, ly, px, py );
						if( px < 0 || py < 0 || px >= rig.width || py >= rig.height )
							continue;
						double du = 0.0, tx = 0.0;
						win.Drum( lx, ly, du, tx );
						double sharp[ 3 ], blur[ 3 ];
						reelColour( atlas, reel, b, b, 1, du, tx, sharp );
						reelColour( atlas, reel, a, b, 96, du, tx, blur );
						const float* o = &img[ ( static_cast< size_t >( py ) * rig.width + px ) * 4 ];
						for( int c = 0; c < 3; ++c )
						{
							errSharp += std::fabs( o[ c ] - sharp[ c ] );
							errBlur += std::fabs( o[ c ] - blur[ c ] );
						}
						n += 3;
					}
			}
			errSharp /= std::max( n, 1 );
			errBlur /= std::max( n, 1 );
		};
		double sharp = 0.0, blur = 0.0, travel = 0.0;
		const double t = rig.plugin.PlaybackSeconds();
		score( rig.Output(), t, BlurFromParam( 1.0f ) * kFrame, sharp, blur, travel );
		if( perturb.noBlur )
			std::swap( sharp, blur );
		Check( blur < 0.5 * sharp && blur < 0.08,
		       fmt( "%dx%d, at speed (%.2f stops a frame): the picture is %.3f from the strip integrated over the shutter, %.3f from the instant", rig.width,
		            rig.height, travel, blur, sharp ) );
		//At rest: no travel, nothing to integrate -- sharp.
		rig.Render( static_cast< int >( std::ceil( ( plan.playback.duration - t ) * 60.0 ) ) + 3 );
		score( rig.Output(), rig.plugin.PlaybackSeconds(), BlurFromParam( 1.0f ) * kFrame, sharp, blur, travel );
		Check( sharp < 0.08 && travel == 0.0, fmt( "%dx%d, at rest: %.3f from the sharp strip", rig.width, rig.height, sharp ) );
	}
	return Verdict();
}

//===========================================================================
// --slots-readback: the payline read out of the rendered frame.
//===========================================================================
int runSlotsReadback( const Perturb& perturb )
{
	std::printf( "\n=== slots readback: the symbols on the payline, read from the picture against the atlas\n" );
	for( const auto& size : { std::pair< int, int > { 640, 360 }, std::pair< int, int > { 320, 180 } } )
		for( int reels : { 3, 5 } )
		{
			Rig rig;
			if( !rig.Init( size.first, size.second ) )
				return 1;
			rig.plugin.SetFlatForTest( 1 );
			rig.plugin.Flags().reelOffset = perturb.reelOffset ? 1.0 : 0.0;
			rig.Set( PT_REELS, reels == 5 ? 1.0f : 0.0f );
			rig.Set( PT_SPIN_TIME, ParamFromSpinTime( 2.0 ) );
			rig.Set( PT_LIGHTS, 0.0f );
			rig.Set( PT_DISPLAY, 0.0f );
			ReelWindow win;
			win.reels  = reels;
			win.zoom   = ZoomFromParam( rig.plugin.GetFloatParameter( PT_ZOOM ) );
			win.width  = rig.width;
			win.height = rig.height;
			int read = 0, wrong = 0;
			double worstMargin = 1e9;
			std::string worstPair;
			const Result kinds[] = { Result::Random, Result::Jackpot, Result::NearMiss, Result::Win, Result::Lose, Result::Fixed };
			for( int k = 0; k < 12; ++k )
			{
				rig.Set( PT_RESULT, static_cast< float >( kinds[ k % 6 ] ) );
				rig.Set( PT_FIXED_NUMBER, static_cast< float >( 1 + k ) );
				rig.Set( PT_SEED, static_cast< float >( 3 + k ) );
				if( !rig.PlayToRest() )
					return 1;
				const Floats img = rig.Output();
				const slots::Plan& plan = rig.plugin.CurrentPlay().slots;
				const SymbolAtlas& atlas = rig.plugin.CurrentSymbols();
				for( int i = 0; i < reels; ++i )
				{
					//Rows across the symbol on the line (a third of a stop either
					//side of the payline, where the drum puts it) and columns across
					//the middle of the reel: each sample's colour, and every
					//candidate symbol's reference there (a strip of that symbol
					//alone, read at stop 0).
					const int candidates = slots::kSymbolCount - 1;
					std::vector< std::array< double, 3 > > seen;
					std::vector< std::vector< std::array< double, 3 > > > refs( static_cast< size_t >( candidates ) );
					const double pitch = 2.0 * kPi / slots::kStops;
					for( double f : { -0.32, -0.16, 0.0, 0.16, 0.32 } )
						for( double lx = -0.6; lx <= 0.6; lx += 0.1 )
						{
							const double ly = std::sin( f * pitch ) / std::sin( 1.5 * pitch );
							int px = 0, py = 0;
							win.Pixel( i, lx, ly, px, py );
							const float* o = &img[ ( static_cast< size_t >( py ) * rig.width + px ) * 4 ];
							seen.push_back( { o[ 0 ], o[ 1 ], o[ 2 ] } );
							double du = 0.0, tx = 0.0;
							win.Drum( lx, ly, du, tx );
							for( int sym = 0; sym < candidates; ++sym )
							{
								slots::Reel only;
								only.symbol.fill( sym );
								std::array< double, 3 > want {};
								reelColour( atlas, only, 0.0, 0.0, 1, du, tx, want.data() );
								refs[ static_cast< size_t >( sym ) ].push_back( want );
							}
						}
					//Pairwise, as polyhedral reads a number: two candidates are judged
					//only where their references disagree by more than 0.1 (the
					//paper both leave blank says nothing), and the symbol read is the
					//one that beats every other. The reference reads the atlas's top
					//level and the shader its mip chain, so each is a little off
					//everywhere; where two symbols differ, the right one is far less.
					auto duel = [ & ]( int a, int b, double& ea, double& eb ) {
						ea = eb = 0.0;
						for( size_t k = 0; k < seen.size(); ++k )
						{
							const auto& ra = refs[ static_cast< size_t >( a ) ][ k ];
							const auto& rb = refs[ static_cast< size_t >( b ) ][ k ];
							double apart = 0.0;
							for( int c = 0; c < 3; ++c )
								apart = std::max( apart, std::fabs( ra[ c ] - rb[ c ] ) );
							if( apart <= 0.1 )
								continue;
							for( int c = 0; c < 3; ++c )
							{
								ea += std::fabs( seen[ k ][ c ] - ra[ c ] );
								eb += std::fabs( seen[ k ][ c ] - rb[ c ] );
							}
						}
					};
					int best = -1;
					for( int a = 0; a < candidates && best < 0; ++a )
					{
						bool beatsAll = true;
						for( int b = 0; b < candidates && beatsAll; ++b )
						{
							if( a == b )
								continue;
							double ea = 0.0, eb = 0.0;
							duel( a, b, ea, eb );
							beatsAll = ea < eb;
						}
						if( beatsAll )
							best = a;
					}
					if( best >= 0 )
						for( int b = 0; b < candidates; ++b )
						{
							if( b == best )
								continue;
							double ea = 0.0, eb = 0.0;
							duel( best, b, ea, eb );
							const double margin = eb / std::max( ea, 1e-9 );
							if( margin < worstMargin )
							{
								worstMargin = margin;
								worstPair   = fmt( "%s over %s by %.1fx", slots::SymbolName( best ), slots::SymbolName( b ), margin );
							}
						}
					const int expected = slots::Reels( SymbolSet::Fruit )[ static_cast< size_t >( i ) ].symbol[ static_cast< size_t >( plan.stops[ static_cast< size_t >( i ) ] ) ];
					++read;
					if( best != expected )
					{
						++wrong;
						if( wrong <= 3 && !perturb.reelOffset )
							std::printf( "        reel %d read %s, the plan drew %s\n", i + 1, slots::SymbolName( best ), slots::SymbolName( expected ) );
					}
				}
			}
			Check( wrong == 0, fmt( "%dx%d, %d reels: %d payline symbols read, %d wrong (closest call: %s)", rig.width, rig.height, reels, read, wrong, worstPair.c_str() ) );
		}
	return Verdict();
}

//===========================================================================
// --roulette: the pocket, the C37 claim, the ball off the track, fairness.
//===========================================================================
/// The number a viewer reads under the ball: the ball's angle against the
/// painted ring's, both as drawn.
int numberUnderBall( const roulette::Plan& p, double t )
{
	V3 ball;
	if( !p.Ball( t, ball ) )
		return -1;
	const std::vector< int >& numbers = roulette::Numbers( p.request.wheel );
	const int N         = static_cast< int >( numbers.size() );
	const double pocket = 2.0 * kPi / N;
	const double u      = ( std::atan2( ball.y, ball.x ) - p.PaintAngle( t ) ) / pocket;
	const long j        = std::lround( u );
	return numbers[ static_cast< size_t >( ( ( j % N ) + N ) % N ) ];
}

int runRoulette( const Perturb& perturb )
{
	std::printf( "\n=== roulette: every pocket of both wheels, the C37 claim, the ball off the track, Random\n" );
	const double lipDrawn = shaderConstant( "roulette", "LIP_TOP    = " );
	double highest       = -1.0;
	for( RouletteWheel wheel : { RouletteWheel::European, RouletteWheel::American } )
	{
		const std::vector< int >& numbers = roulette::Numbers( wheel );
		int wrong = 0, unsettled = 0, plans = 0;
		for( int n : numbers )
		{
			roulette::Request r;
			r.wheel      = wheel;
			r.result     = Result::Fixed;
			r.bet        = n;
			r.seed       = static_cast< uint32_t >( 17 + n );
			r.play       = 1;
			r.duration   = 5.0;
			r.rotorSpeed = RotorSpeedFromParam( 0.5f );
			r.noShift    = perturb.noShift;
			const roulette::Plan p = roulette::MakePlan( r );
			++plans;
			unsettled += p.sim.settled ? 0 : 1;
			const double after = p.playback.duration + 0.5;
			const int shown    = numberUnderBall( p, after );
			wrong += ( shown != n || p.outcome.value != n ) ? 1 : 0;
			for( const V3& k : p.sim.keys )
				highest = std::max( highest, k.z + roulette::kBallRadius );
		}
		Check( wrong == 0 && unsettled == 0, fmt( "%s: every number, Fixed: the ball at rest in the pocket painted with it, read from the ball and the ring as drawn (%d of %d wrong, %d unsettled)",
		                                       wheel == RouletteWheel::European ? "European" : "American", wrong, plans, unsettled ) );
	}
	Check( highest < lipDrawn, fmt( "the ball never rises above the drawn lip: top of the ball at most %.4f m, the lip drawn to %.3f m", highest, lipDrawn ) );

	//C37: the frets are placed from the rotor's fractional pocket alone, so
	//whole pockets of turn cannot change one bit of the ball's path.
	{
		roulette::Launch L;
		L.ballSpeed  = 2.2;
		L.ballAngle  = 1.1;
		L.fretPhase  = 0.31;
		L.rotorSpeed = 2.5;
		L.pockets    = 37;
		const roulette::Simulation base = roulette::Simulate( L );
		int identical = 0, pocketsRight = 0;
		const int turns[] = { 1, 5, 18, 36 };
		for( int k : turns )
		{
			roulette::Launch m = L;
			m.fretTurns        = k;
			if( perturb.fretsSeeShift )
				m.fretNudge = 0.5;
			const roulette::Simulation s = roulette::Simulate( m );
			const bool same = s.keys.size() == base.keys.size() && std::memcmp( s.keys.data(), base.keys.data(), s.keys.size() * sizeof( V3 ) ) == 0;
			identical += same ? 1 : 0;
			pocketsRight += s.pocket == ( ( base.pocket - k ) % 37 + 37 ) % 37 ? 1 : 0;
		}
		Check( identical == 4 && pocketsRight == 4 && base.settled && base.keys.size() > 100,
		       fmt( "C37: the rotor turned 1, 5, 18 and 36 whole pockets, the ball's path bit-identical (%d of 4), its pocket in the rotor's frame moved by k (%d of 4), %zu keys",
		            identical, pocketsRight, base.keys.size() ) );
	}

	//The ball leaves the lip when v^2 = g r tan(alpha), and not before.
	{
		int within = 0, n = 0;
		double worst = 0.0;
		for( double speed : { 1.4, 2.0, 2.8, 3.6, 4.4 } )
			for( double angle : { 0.2, 2.9 } )
			{
				roulette::Launch L;
				L.ballSpeed = speed;
				L.ballAngle = angle;
				L.fretPhase = 0.6;
				const roulette::Simulation s = roulette::Simulate( L );
				const double want = roulette::kGravity * s.departRadius * roulette::kTrackSlope;
				const double err  = std::fabs( s.departSpeed * s.departSpeed / want - 1.0 );
				worst             = std::max( worst, err );
				within += err < 0.02 && s.departTime > 0.0 ? 1 : 0;
				++n;
			}
		Check( within == n, fmt( "%d releases: the ball leaves the lip within 2%% of v^2 = g r tan 14 (worst %.2f%%)", n, 100.0 * worst ) );
	}

	//Random: uniform over the pockets (the draw), and the plan shows the draw.
	for( RouletteWheel wheel : { RouletteWheel::European, RouletteWheel::American } )
	{
		const int N = static_cast< int >( roulette::Numbers( wheel ).size() );
		const long M = static_cast< long >( N ) * 300;
		std::vector< long > counts( static_cast< size_t >( N ), 0 );
		roulette::Request r;
		r.wheel      = wheel;
		r.result     = Result::Random;
		r.biasedDraw = perturb.biasedDraw;
		for( long k = 0; k < M; ++k )
		{
			r.seed = static_cast< uint32_t >( k / 1000 );
			r.play = static_cast< uint32_t >( k % 1000 );
			++counts[ static_cast< size_t >( roulette::Wanted( r ) ) ];
		}
		const double chi = chiSquare( counts, std::vector< double >( static_cast< size_t >( N ), static_cast< double >( M ) / N ) );
		Check( chi < chiSquareCritical( N - 1 ), fmt( "%s Random: chi-square %.1f over %ld spins, %d pockets (critical %.1f at p = 0.001)", wheel == RouletteWheel::European ? "European" : "American", chi, M, N,
		                                              chiSquareCritical( N - 1 ) ) );
	}
	{
		int agree = 0;
		for( uint32_t seed = 1; seed <= 12; ++seed )
		{
			roulette::Request r;
			r.result   = Result::Random;
			r.seed     = seed;
			r.play     = 3;
			r.duration = 4.0;
			const roulette::Plan p = roulette::MakePlan( r );
			agree += p.outcome.value == roulette::Numbers( r.wheel )[ static_cast< size_t >( roulette::Wanted( r ) ) ] && numberUnderBall( p, p.playback.duration + 0.3 ) == p.outcome.value ? 1 : 0;
		}
		Check( agree == 12, fmt( "12 Random spins end to end: the ball rests in the number drawn (%d of 12)", agree ) );
	}
	return Verdict();
}

//===========================================================================
// --wheel: the money wheel.
//===========================================================================
int segmentUnderClapper( const wheel::Plan& p, double t )
{
	const double seg = 2.0 * kPi / p.segments;
	const long j     = static_cast< long >( std::floor( wrapAngle( 0.5 * kPi - p.PaintAngle( t ) ) / seg ) );
	return static_cast< int >( ( ( j % p.segments ) + p.segments ) % p.segments );
}

int runWheel( const Perturb& perturb )
{
	std::printf( "\n=== money wheel: every value, the C54 claim, fairness, the clapper takes the energy\n" );
	const std::vector< int >& layout = wheel::Layout();
	{
		int wrong = 0, plans = 0, unsettled = 0;
		std::set< int > segments;
		for( int bet : { 1, 2, 5, 10, 20, 40, 45 } )
			for( uint32_t seed = 1; seed <= 5; ++seed )
			{
				wheel::Request r;
				r.result    = Result::Fixed;
				r.bet       = bet;
				r.seed      = seed;
				r.play      = 2;
				r.duration  = 6.0;
				r.stiffness = ClapperFromParam( 0.23f );
				r.paintNow  = 0.4 * seed;
				r.noShift   = perturb.noShift;
				const wheel::Plan p = wheel::MakePlan( r );
				++plans;
				unsettled += p.sim.settled ? 0 : 1;
				const int j = segmentUnderClapper( p, p.playback.duration + 0.5 );
				segments.insert( j );
				wrong += ( layout[ static_cast< size_t >( j ) ] != bet || p.outcome.value != bet ) ? 1 : 0;
			}
		Check( wrong == 0 && unsettled == 0, fmt( "Fixed, every value: the segment under the clapper as drawn shows it (%d of %d wrong, %d unsettled, %zu different segments)", wrong, plans, unsettled, segments.size() ) );
	}
	{
		wheel::Release r;
		r.speed     = 6.0;
		r.phase     = 0.287;
		r.stiffness = 4.0;
		const wheel::Simulation base = wheel::Simulate( r );
		int identical = 0, right = 0;
		for( long k : { 1L, 7L, 27L, 53L } )
		{
			wheel::Release m = r;
			m.turns          = k;
			if( perturb.pegsSeeShift )
				m.pegTurn = 0.5;
			const wheel::Simulation s = wheel::Simulate( m );
			const bool same = s.phase.size() == base.phase.size() && std::memcmp( s.phase.data(), base.phase.data(), s.phase.size() * sizeof( double ) ) == 0
			                  && std::memcmp( s.clapper.data(), base.clapper.data(), s.clapper.size() * sizeof( double ) ) == 0;
			identical += same ? 1 : 0;
			right += s.gap == static_cast< int >( ( ( base.gap - k ) % 54 + 54 ) % 54 ) ? 1 : 0;
		}
		Check( identical == 4 && right == 4 && base.settled && base.phase.size() > 100,
		       fmt( "C54: the wheel turned 1, 7, 27 and 53 whole segments, the pegs' phase and the clapper bit-identical (%d of 4), the segment under it moved by k (%d of 4)", identical, right ) );
		int took = 0;
		std::vector< double > loss = base.pegLoss;
		for( double l : loss )
			took += l > 0.0 ? 1 : 0;
		std::sort( loss.begin(), loss.end() );
		const double median = loss.empty() ? 0.0 : loss[ loss.size() / 2 ];
		Check( took == static_cast< int >( loss.size() ) && !loss.empty() && median > 5.0 * wheel::BearingWorkPerSegment(),
		       fmt( "every one of %zu peg passages took energy; the median %.2f J against the bearing's %.3f J a segment: the clapper is what slows it", loss.size(), median,
		            wheel::BearingWorkPerSegment() ) );
	}
	{
		//Random: each segment 1/54 (which is how a one-segment bias shows),
		//so each value its count / 54.
		const long M = 54L * 400;
		std::vector< long > bySegment( 54, 0 );
		std::map< int, long > byValue;
		std::map< int, int > count;
		for( int v : layout )
			++count[ v ];
		wheel::Request r;
		r.result     = Result::Random;
		r.biasedDraw = perturb.biasedDraw;
		for( long k = 0; k < M; ++k )
		{
			r.seed = static_cast< uint32_t >( k / 1000 );
			r.play = static_cast< uint32_t >( k % 1000 );
			const int j = wheel::Wanted( r );
			++bySegment[ static_cast< size_t >( j ) ];
			++byValue[ layout[ static_cast< size_t >( j ) ] ];
		}
		const double chiSeg = chiSquare( bySegment, std::vector< double >( 54, static_cast< double >( M ) / 54.0 ) );
		std::vector< long > values;
		std::vector< double > expected;
		std::string shares;
		for( const auto& c : count )
		{
			values.push_back( byValue[ c.first ] );
			expected.push_back( static_cast< double >( M ) * c.second / 54.0 );
			shares += fmt( " %s %.3f/%.3f", wheel::Name( c.first ).c_str(), static_cast< double >( byValue[ c.first ] ) / M, c.second / 54.0 );
		}
		const double chiVal = chiSquare( values, expected );
		Check( chiSeg < chiSquareCritical( 53 ) && chiVal < chiSquareCritical( static_cast< int >( values.size() ) - 1 ),
		       fmt( "Random over %ld spins: chi-square %.1f over the segments (critical %.1f), %.1f over the values (critical %.1f)", M, chiSeg, chiSquareCritical( 53 ), chiVal,
		            chiSquareCritical( static_cast< int >( values.size() ) - 1 ) ) );
		std::printf( "        measured/expected:%s\n", shares.c_str() );
	}
	return Verdict();
}

//===========================================================================
// --craps: the dice show the total asked for; the pass line's state machine.
//===========================================================================
int topValue( const craps::Plan& p, int i, double t )
{
	V3 x;
	M3 r;
	if( !p.DieAt( i, t, x, r ) )
		return -1;
	const dice::geo::Solid& cube = dice::geo::GetSolid( dice::geo::Shape::Cube );
	const dice::geo::Labelling& labels = dice::geo::GetLabelling( dice::geo::DieType::D6, 0 );
	return labels.digit[ static_cast< size_t >( dice::geo::TopItem( cube, false, r ) ) ];
}

int runCraps( const Perturb& perturb )
{
	std::printf( "\n=== craps: every total, from the dice as drawn; the throw; the pass line\n" );
	const double side = dice::geo::GetSolid( dice::geo::Shape::Cube ).inradius;
	int wrong = 0, plans = 0, fellBack = 0, noWall = 0, notFlat = 0, touching = 0;
	long steps = 0;
	for( int total = 2; total <= 12; ++total )
		for( uint32_t seed = 1; seed <= 4; ++seed )
		{
			craps::Request r;
			r.result           = Result::Fixed;
			r.fixed            = total;
			r.seed             = seed;
			r.play             = static_cast< uint32_t >( total );
			r.duration         = 3.0;
			r.identitySymmetry = perturb.identitySymmetry;
			const craps::Plan p = craps::MakePlan( r );
			++plans;
			if( p.idle )
			{
				++fellBack;
				continue;
			}
			steps += p.stats.steps;
			const double end = p.playback.duration + 0.5;
			const int a = topValue( p, 0, end ), b = topValue( p, 1, end );
			wrong += ( a + b != total || p.outcome.value != total ) ? 1 : 0;
			noWall += p.hitWall ? 0 : 1;
			V3 x0, x1;
			M3 r0, r1;
			p.DieAt( 0, end, x0, r0 );
			p.DieAt( 1, end, x1, r1 );
			notFlat += ( std::fabs( x0.y - side ) > 1e-6 || std::fabs( x1.y - side ) > 1e-6 ) ? 1 : 0;
			touching += Length( x0 - x1 ) < 2.0 * side - 1e-6 ? 1 : 0;
		}
	Check( wrong == 0 && fellBack == 0 && steps > 0, fmt( "every total 2..12, Fixed: the faces on top of the dice as drawn add up to it (%d of %d wrong, %d fell back to rest, %ld physics steps)", wrong, plans, fellBack, steps ) );
	Check( noWall == 0 && notFlat == 0 && touching == 0, fmt( "every throw reached the back wall (%d short), every die at rest flat on the felt (%d not), none inside the other (%d)", noWall, notFlat, touching ) );

	//The pass line: a scripted shooter.
	struct Roll
	{
		int point, total, decision, after;
	};
	const Roll script[] = { { 0, 7, 1, 0 }, { 0, 11, 1, 0 }, { 0, 2, -1, 0 }, { 0, 3, -1, 0 }, { 0, 12, -1, 0 }, { 0, 6, 0, 6 },
		                    { 6, 8, 0, 6 }, { 6, 11, 0, 6 }, { 6, 6, 1, 0 }, { 0, 4, 0, 4 }, { 4, 7, -1, 0 }, { 0, 10, 0, 10 }, { 10, 10, 1, 0 } };
	int bad = 0;
	for( const Roll& roll : script )
		bad += ( craps::Decide( roll.point, roll.total ) != roll.decision || craps::PointAfter( roll.point, roll.total ) != roll.after ) ? 1 : 0;
	Check( bad == 0, fmt( "the pass line through a scripted shooter: naturals, craps, a point made, a seven-out (%d of %zu rolls wrong)", bad, sizeof( script ) / sizeof( script[ 0 ] ) ) );
	int asked = 0, kept = 0;
	for( int point : { 0, 4, 5, 6, 8, 9, 10 } )
		for( Result kind : { Result::Win, Result::Lose } )
			for( uint32_t seed = 1; seed <= 6; ++seed )
			{
				craps::Request r;
				r.result = kind;
				r.point  = point;
				r.seed   = seed;
				const std::array< int, 2 > d = craps::DrawDice( r );
				const int decision = craps::Decide( point, d[ 0 ] + d[ 1 ] );
				kept += ( kind == Result::Win ? decision > 0 : decision < 0 ) ? 1 : 0;
				++asked;
			}
	Check( kept == asked, fmt( "Win and Lose against every point: the dice drawn decide that way (%d of %d)", kept, asked ) );
	return Verdict();
}

//===========================================================================
// --lottery: the numbers drawn are the numbers asked for; the drum.
//===========================================================================
int runLottery( const Perturb& perturb )
{
	std::printf( "\n=== lottery: the balls on the rack are the numbers drawn, and the drum keeps its balls\n" );
	int wrong = 0, plans = 0, notBijection = 0, notRising = 0, fixedFirst = 0;
	double overlap = 0.0, escape = 0.0;
	for( int N : { 10, 25, 49, 75 } )
		for( int k = 0; k < 4; ++k )
		{
			lottery::Request r;
			r.balls    = N;
			r.draw     = std::min( 6, N );
			r.result   = k < 3 ? Result::Fixed : Result::Random;
			r.bet      = k == 0 ? 1 : k == 1 ? ( N + 1 ) / 2 : N;
			r.seed     = static_cast< uint32_t >( 5 + k );
			r.play     = 1;
			r.duration = 12.0;
			r.air      = AirFromParam( 0.43f );
			r.identityPermutation = perturb.identityPermutation;
			const lottery::Plan p = lottery::MakePlan( r );
			++plans;
			fixedFirst += ( r.result == Result::Fixed && ( p.numbers.empty() || p.numbers[ 0 ] != r.bet ) ) ? 1 : 0;
			//The rack at the end, left to right.
			std::vector< lottery::BallState > racked;
			for( const lottery::BallState& b : p.Balls( p.playback.duration + 0.5 ) )
				if( b.x.z > lottery::kDrum + 0.05 )
					racked.push_back( b );
			std::sort( racked.begin(), racked.end(), []( const lottery::BallState& a, const lottery::BallState& b ) { return a.x.x < b.x.x; } );
			bool same = racked.size() == p.numbers.size();
			for( size_t i = 0; same && i < racked.size(); ++i )
				same = racked[ i ].number == p.numbers[ i ];
			wrong += same ? 0 : 1;
			std::vector< int > paint = p.paint;
			std::sort( paint.begin(), paint.end() );
			for( int i = 0; i < N; ++i )
				notBijection += paint[ static_cast< size_t >( i ) ] != i + 1 ? 1 : 0;
			overlap = std::max( overlap, p.sim.maxOverlap );
			escape  = std::max( escape, p.sim.maxEscape );
			//Each drawn ball rises up the tube: its height never falls on the way.
			for( size_t c = 0; c < p.sim.captured.size(); ++c )
			{
				double last = -1.0;
				for( double s = 0.0; s <= lottery::Plan::kRise; s += 0.01 )
				{
					const double t = p.playback.duration * 0.0;
					(void)t;
					const double sim = p.drain + p.sim.caughtAt[ c ] + s;
					//Playback seconds for that simulated time: invert the rate curve by bisection.
					double lo = 0.0, hi = p.playback.duration;
					for( int it = 0; it < 50; ++it )
					{
						const double mid = 0.5 * ( lo + hi );
						( p.playback.SimTime( mid ) < sim ? lo : hi ) = mid;
					}
					for( const lottery::BallState& b : p.Balls( hi ) )
						if( b.number == p.paint[ static_cast< size_t >( p.sim.captured[ c ] ) ] )
						{
							if( b.x.z < last - 1e-9 )
								++notRising;
							last = b.x.z;
						}
				}
			}
		}
	Check( wrong == 0 && fixedFirst == 0, fmt( "%d draws, 10 to 75 balls: the balls on the rack, left to right, are the numbers drawn (%d wrong); Fixed's number first (%d not)", plans, wrong, fixedFirst ) );
	Check( notBijection == 0, fmt( "the paint is a permutation of 1..N in every draw (%d numbers missing or doubled)", notBijection ) );
	Check( notRising == 0, fmt( "every drawn ball rises up the tube (%d samples fell)", notRising ) );
	//Slop: one step's closing at 4.5 m/s, 1/1500 s, is 3 mm; the projection
	//takes it out the same step, so a deeper overlap is a solver fault.
	Check( overlap <= 0.003 && escape <= 1e-9, fmt( "balls never overlap more than 3 mm (worst %.2f mm) nor leave the glass (worst %.3g m)", overlap * 1000.0, escape ) );
	{
		const int N = 49;
		const long M = 49L * 300;
		std::vector< long > counts( N, 0 );
		lottery::Request r;
		r.balls      = N;
		r.draw       = 1;
		r.result     = Result::Random;
		r.biasedDraw = perturb.biasedDraw;
		for( long k = 0; k < M; ++k )
		{
			r.seed = static_cast< uint32_t >( k / 1000 );
			r.play = static_cast< uint32_t >( k % 1000 );
			++counts[ static_cast< size_t >( lottery::DrawNumbers( r )[ 0 ] - 1 ) ];
		}
		const double chi = chiSquare( counts, std::vector< double >( N, static_cast< double >( M ) / N ) );
		Check( chi < chiSquareCritical( N - 1 ), fmt( "Random, 49 balls: chi-square %.1f over %ld first balls (critical %.1f)", chi, M, chiSquareCritical( N - 1 ) ) );
	}
	return Verdict();
}

//===========================================================================
// --shower: flight, contacts, the pile, Euler's disk.
//===========================================================================
int runShower( const Perturb& perturb )
{
	std::printf( "\n=== shower: free flight against the closed form, energy at contact, flat in the pile, Euler's disk\n" );
	//Falling face down from rest under quadratic drag: v = -V tanh( g t / V ),
	//y = y0 - V^2 / g ln cosh( g t / V ), V = sqrt( g / k ).
	{
		Shower sh;
		sh.settings.pile   = false;
		sh.settings.size   = 0.06;
		sh.settings.noDrag = perturb.noDrag;
		Piece p;
		p.kind   = PieceKind::Coin;
		p.radius = 0.5 * sh.settings.size * 0.615;
		p.half   = p.radius * 0.075;
		p.q      = FromMatrix( AxisAngle( { 1, 0, 0 }, -0.5 * kPi ) );//the disc's axis vertical: face on to the fall
		p.x      = { 0.0, 50.0, 0.0 };
		const double mpu = sh.MetresPerUnit( p );
		const double g   = 9.81 / mpu;
		const double k   = Shower::kCoinFace * mpu;
		const double V   = std::sqrt( g / k );
		const double T   = 1.5;
		const int steps  = static_cast< int >( std::lround( T / Shower::kDt ) );
		for( int i = 0; i < steps; ++i )
			sh.StepPiece( p );
		const double y = 50.0 - V * V / g * std::log( std::cosh( g * T / V ) );
		const double v = -V * std::tanh( g * T / V );
		//The integrator is first order: its error by T is about half a step's
		//fall at the end speed for every step taken, g T dt / 2, doubled.
		const double tolerance = g * T * Shower::kDt;
		Check( std::fabs( p.x.y - y ) < tolerance && std::fabs( p.v.y - v ) < 2.0 * g * Shower::kDt * 10.0,
		       fmt( "a coin falling face on for %.1f s: y %.4f against %.4f (tolerance %.4f, g T dt), v %.3f against %.3f frame heights/s", T, p.x.y, y, tolerance, p.v.y, v ) );
	}
	//The tumble: in the air nothing torques a piece, so its angular momentum
	//(world) is kept while its spin axis wobbles round it.
	{
		Shower sh;
		sh.settings.pile   = false;
		sh.settings.noDrag = true;
		sh.settings.noGyro = perturb.noGyro;
		Piece p;
		p.kind   = PieceKind::Chip;
		p.radius = 0.03;
		p.half   = p.radius * 0.085;
		p.q      = FromMatrix( AxisAngle( Normalise( V3 { 0.3, 1.0, 0.2 } ), 0.7 ) );
		p.x      = { 0.0, 1e3, 0.0 };
		p.w      = ToMatrix( p.q ) * V3 { 4.0, -2.5, 30.0 };//mostly about its axis, with a wobble
		auto momentum = [ & ]( const Piece& q ) {
			const M3 r     = ToMatrix( q.q );
			const V3 wb    = Transpose( r ) * q.w;
			const double h = 2.0 * q.half;
			const double axial = 0.5 * q.radius * q.radius, across = 0.25 * q.radius * q.radius + h * h / 12.0;
			return r * V3 { across * wb.x, across * wb.y, axial * wb.z };
		};
		const V3 L0  = momentum( p );
		double drift = 0.0, axisMoved = 0.0;
		const V3 axis0 = ToMatrix( p.q ) * V3 { 0, 0, 1 };
		for( int i = 0; i < 1200; ++i )
		{
			sh.StepPiece( p );
			drift     = std::max( drift, Length( momentum( p ) - L0 ) / Length( L0 ) );
			axisMoved = std::max( axisMoved, std::acos( std::clamp( Dot( ToMatrix( p.q ) * V3 { 0, 0, 1 }, axis0 ), -1.0, 1.0 ) ) );
		}
		//The integrator is first order: a step's error in L is about
		//|w| dt of its turn, compounded over 1200 steps of a wobble that comes
		//round on itself -- 2% is the room that allows, and it is a choice.
		Check( drift < 0.02 && axisMoved > 0.1, fmt( "a chip tumbling for 1 s: its angular momentum kept to %.2f%% while its axis wobbled through %.0f degrees", 100.0 * drift, axisMoved * 180.0 / kPi ) );
	}
	//A real shower onto the pile.
	{
		Shower sh;
		sh.settings.pattern = Pattern::Rain;
		sh.settings.pieces  = Pieces::Mixed;
		sh.settings.rate    = 120.0;
		sh.settings.size    = 0.06;
		sh.settings.pile    = true;
		sh.settings.restitution = perturb.superBounce ? 1.3 : -1.0;
		sh.seed = 9;
		sh.Clear();
		sh.Start( 3.0 );
		for( int f = 0; f < 60 * 9; ++f )
			sh.Advance( kFrame, false );
		//Every piece thrown is judged, not only those that came to rest (0.1.0
		//judged 277 of 362): each is at rest in the pile, gone off the frame
		//or the table, or still moving -- and one still moving must BE moving:
		//a copy stepped on for half a second comes to rest, or travels or
		//turns. (In 0.1.0 a piece stopped leaning on a step of the pile did
		//neither, for ever.) Nothing has reached its linger yet (9 s of 12).
		//At rest a piece lies flat to within a degree or -- stopped steeper
		//than the settle's 16-degree gate -- as it lay.
		int resting = 0, flat = 0, leaning = 0, moving = 0, between = 0, stuck = 0;
		auto axisOf = []( const Piece& p ) { return ToMatrix( p.q ) * V3 { 0, 0, 1 }; };
		std::vector< Piece > movers;
		for( const Piece& p : sh.Pieces() )
		{
			if( !p.resting )
			{
				++moving;
				movers.push_back( p );
				continue;
			}
			++resting;
			const double up = std::fabs( axisOf( p ).y );
			if( up >= std::cos( kPi / 180.0 ) )
				++flat;
			else if( up <= 0.96 )
				++leaning;
			else
				++between;
		}
		const long accounted = static_cast< long >( sh.Pieces().size() ) + sh.culled + sh.faded;
		Check( sh.energyRises == 0 && sh.contactSteps > 0 && sh.spawned > 0,
		       fmt( "%ld pieces, %ld contact steps: no contact ever left a piece with more energy than it found (%ld did, worst +%.3g)", sh.spawned, sh.contactSteps, sh.energyRises, sh.worstRise ) );
		for( Piece& q : movers )
		{
			const V3 x0 = q.x, a0 = axisOf( q );
			double travelled = 0.0, turned = 0.0;
			for( int i = 0; i < 600 && !q.resting; ++i )
			{
				sh.StepPiece( q );
				travelled = std::max( travelled, Length( q.x - x0 ) );
				turned    = std::max( turned, std::acos( std::clamp( Dot( axisOf( q ), a0 ), -1.0, 1.0 ) ) );
			}
			stuck += q.resting || travelled > 1e-3 || turned > kPi / 180.0 ? 0 : 1;
		}
		Check( resting > 0 && stuck == 0 && accounted == sh.spawned && sh.faded == 0,
		       fmt( "all %ld pieces judged, 6 s after the shower: %d at rest in the pile, %ld gone off the frame or the table, %d still moving (%d of them stuck), %ld faded",
		            sh.spawned, resting, sh.culled, moving, stuck, sh.faded ) );
		Check( flat + leaning == resting && between == 0 && sh.worstSnap <= 16.3,
		       fmt( "of the %d at rest, %d flat within 1 degree and %d laid as they lay, steeper than 16 degrees (%d between); none was turned more than %.1f degrees to lie down (the settle's 16-degree gate)", resting, flat, leaning, between, sh.worstSnap ) );
	}
	//Euler's disk: a coin rolling on its edge, leaning over. A disc rolling
	//at lean alpha turns its contact round at Omega^2 = 4 g / ( r sin alpha ):
	//faster and faster as it flattens, which is the whirr.
	{
		Shower sh;
		sh.settings.pile   = true;
		sh.settings.size   = 0.1;
		sh.settings.ballInertia = perturb.ballInertia;
		sh.Clear();
		Piece p;
		p.kind   = PieceKind::Coin;
		p.radius = 0.05;
		p.half   = p.radius * 0.075;
		const double alpha = 0.35;
		p.q = FromMatrix( AxisAngle( { 0, 0, 1 }, -alpha ) * AxisAngle( { 1, 0, 0 }, -0.5 * kPi ) );
		p.x = { 0.0, Shower::kFloor + p.radius * std::sin( alpha ) + p.half * std::cos( alpha ) + 1e-4, 0.0 };
		const double g = 9.81 / sh.MetresPerUnit( p );
		p.w            = { 0.0, std::sqrt( 4.0 * g / ( p.radius * std::sin( alpha ) ) ), 0.0 };
		struct Window
		{
			double lean, rate;
		};
		std::vector< Window > windows;
		double lastAz = 0.0, turned = 0.0, lean = 0.0;
		int n = 0;
		for( int step = 0; step < 1200 * 6 && !p.resting; ++step )
		{
			sh.StepPiece( p );
			const V3 axis = ToMatrix( p.q ) * V3 { 0, 0, 1 };
			const V3 down = V3 { 0, -1, 0 } - axis * Dot( V3 { 0, -1, 0 }, axis );
			const double az = std::atan2( down.z, down.x );
			if( step > 0 )
			{
				double d = az - lastAz;
				d -= 2.0 * kPi * std::floor( d / ( 2.0 * kPi ) + 0.5 );
				turned += d;
				lean += std::acos( std::clamp( std::fabs( axis.y ), 0.0, 1.0 ) );
				++n;
			}
			lastAz = az;
			if( n == 120 )
			{
				windows.push_back( { lean / n, std::fabs( turned ) / ( n * Shower::kDt ) } );
				turned = lean = 0.0;
				n = 0;
			}
		}
		//Every window after the launch's first quarter second, leaning 1 to 10
		//degrees, against the law. 15% is a choice: the law is for a disc of no
		//thickness (this one is 0.15 r thick) at a steady lean (the window
		//averages a lean that falls through it).
		int within = 0, judged = 0;
		double slowest = 1e9, fastest = 0.0, worst = 0.0;
		std::string trace;
		for( size_t i = 3; i < windows.size(); ++i )
		{
			const Window& w = windows[ i ];
			if( w.lean < kPi / 180.0 || w.lean > 10.0 * kPi / 180.0 )
				continue;
			const double law = std::sqrt( 4.0 * g / ( p.radius * std::sin( w.lean ) ) );
			const double err = std::fabs( w.rate / law - 1.0 );
			worst            = std::max( worst, err );
			within += err < 0.15 ? 1 : 0;
			++judged;
			slowest = std::min( slowest, w.rate );
			fastest = std::max( fastest, w.rate );
			trace += fmt( " %.1f deg %.0f/%.0f", w.lean * 180.0 / kPi, w.rate, law );
		}
		Check( judged >= 5 && within == judged && fastest > 1.8 * slowest,
		       fmt( "Euler's disk: %d windows from 10 to 1 degree of lean, the contact's rate within 15%% of Omega^2 = 4 g / ( r sin alpha ) in %d (worst %.0f%%), rising %.1fx as it flattened:%s",
		            judged, within, 100.0 * worst, fastest / std::max( slowest, 1e-9 ), trace.c_str() ) );
	}
	return Verdict();
}

//===========================================================================
// --pile: the shower clears, stays on the table, never stalls, and leaves the
// table flat when it has gone (jackpot#3). Driven as the plugin's Tick drives
// it: the settings every frame, a press of Shower Now a Start( 2.5 ), and
// Advance( 1/60, Always ).
//===========================================================================
void pileSettings( Shower& sh, const Perturb& perturb, float amount )
{
	sh.settings.pattern    = Pattern::Rain;
	sh.settings.pieces     = Pieces::Mixed;
	sh.settings.rate       = AmountFromParam( amount );
	sh.settings.size       = PieceSizeFromParam( ParamFromPieceSize( 0.06 ) );//the default Piece Size
	sh.settings.aspect     = 16.0 / 9.0;
	sh.settings.pile       = true;
	sh.settings.noAgeing   = perturb.noAgeing;
	sh.settings.noEdgeCull = perturb.noEdgeCull;
	sh.settings.noRebuild  = perturb.noRebuild;
}

/// How far the table stands above its floor anywhere, pile included: 0 when
/// the height field is flat. FloorAt sampled finer than the grid's cells and
/// wider than the grid.
double highestPile( const Shower& sh )
{
	double most = 0.0;
	for( int i = 0; i <= 520; ++i )
		for( int k = 0; k <= 280; ++k )
			most = std::max( most, sh.FloorAt( -1.3 + 0.005 * i, -0.7 + 0.005 * k ) - Shower::kFloor );
	return most;
}

/// The furthest any piece is past the table's front or back edge by its
/// near rim (0 at the edge): above 0, a piece is off the table.
double pastTheEdge( const Shower& sh )
{
	double worst = -1e9;
	for( const Piece& p : sh.Pieces() )
		worst = std::max( worst, std::fabs( p.x.z ) - p.radius - Shower::kTableHalfZ );
	return worst;
}

int runPile( const Perturb& perturb )
{
	std::printf( "\n=== pile: the shower clears, stays on the table, never stalls, and leaves the table flat\n" );
	double worstEdge = -1e9, worstZ = 0.0;
	auto watch       = [ & ]( const Shower& sh ) {
		worstEdge = std::max( worstEdge, pastTheEdge( sh ) );
		for( const Piece& p : sh.Pieces() )
			if( std::fabs( p.x.z ) > std::fabs( worstZ ) )
				worstZ = p.x.z;
	};
	//A: three presses of Shower Now on Chips, Pieces to Coins, three more,
	//then nothing, at the default Amount: 30 s after the last press the table
	//is clear. The last press's pieces are thrown by 27.5 s and fade 12 s
	//later (kLinger), in 0.5 s, so it is clear by 40 s; 15 s to spare.
	{
		Shower sh;
		pileSettings( sh, perturb, 0.45f );
		sh.seed = 0;
		sh.Clear();
		const double presses[] = { 3.0, 7.0, 11.0, 17.0, 21.0, 25.0 };
		const double last      = 25.0;
		const int frames       = static_cast< int >( std::lround( ( last + 30.0 ) * 60.0 ) );
		long chipsThrown       = 0;
		for( int f = 0; f < frames; ++f )
		{
			sh.settings.pieces = f < 14 * 60 ? Pieces::Chips : Pieces::Coins;
			for( double press : presses )
				if( f == static_cast< int >( std::lround( press * 60.0 ) ) )
					sh.Start( 2.5 );
			if( f == 14 * 60 )
				chipsThrown = sh.spawned;
			sh.Advance( kFrame, false );
			watch( sh );
		}
		int chips = 0;
		for( const Piece& p : sh.Pieces() )
			chips += p.kind == PieceKind::Chip ? 1 : 0;
		Check( sh.spawned > 0 && sh.Pieces().empty(),
		       fmt( "chips, three presses of Shower Now, then coins, three more, then quiet: 30 s after the last, %zu of %ld pieces left (%d of the %ld chips); %ld faded, %ld off the table",
		            sh.Pieces().size(), sh.spawned, chips, chipsThrown, sh.faded, sh.culled ) );
		//D, once empty: nothing is left under the table either.
		const double h = highestPile( sh );
		Check( h == 0.0, fmt( "the pile gone, the table is flat again: FloorAt is the floor everywhere (at most %.4f above it)", h ) );
	}
	//C: Always at Amount 1.0 (400 a second, a 900-piece pool) for a minute:
	//the last ten seconds still throw at least half of what was asked.
	{
		Shower sh;
		pileSettings( sh, perturb, 1.0f );
		sh.seed = 3;
		sh.Clear();
		const int seconds = 60;
		long before = 0;
		for( int f = 0; f < seconds * 60; ++f )
		{
			if( f == ( seconds - 10 ) * 60 )
				before = sh.spawned;
			sh.Advance( kFrame, true );
			watch( sh );
		}
		const long thrown   = sh.spawned - before;
		const double wanted = sh.settings.rate * 10.0;
		Check( thrown >= 0.5 * wanted,
		       fmt( "Always at Amount 1.0 for %d s: %ld thrown in the last 10 s of %.0f asked (%.0f%%; at least 50%%), %zu pieces in the pool of %d",
		            seconds, thrown, wanted, 100.0 * thrown / wanted, sh.Pieces().size(), Shower::kMaxPieces ) );
		//D, after Pile off and on again mid-shower: what was lying there has
		//gone, and so has its height.
		sh.settings.pile = false;
		for( int f = 0; f < 60; ++f )
		{
			sh.Advance( kFrame, true );
			watch( sh );
		}
		sh.settings.pile = true;
		sh.Advance( kFrame, true );
		watch( sh );
		const double h = highestPile( sh );
		Check( h == 0.0, fmt( "Pile off for a second and on again: FloorAt is the floor everywhere (at most %.4f above it)", h ) );
	}
	//B, over every frame of both.
	Check( worstEdge <= 0.0,
	       fmt( "no piece ever further than its radius past the table's edge (z beyond +/-%.2f): the furthest %.3f past, the furthest z %.2f", Shower::kTableHalfZ, std::max( worstEdge, 0.0 ), worstZ ) );
	return Verdict();
}

//===========================================================================
// --duration: every game ends at Spin Time.
//===========================================================================
struct GameState
{
	std::vector< double > values;
	bool operator==( const GameState& o ) const { return values == o.values; }
	double Distance( const GameState& o ) const
	{
		double d = 0.0;
		for( size_t i = 0; i < values.size() && i < o.values.size(); ++i )
			d = std::max( d, std::fabs( values[ i ] - o.values[ i ] ) );
		return values.size() == o.values.size() ? d : 1e9;
	}
};

/// What a viewer sees moving, game by game: the reels; the ball against the
/// ring; the painted wheel; the dice; the balls.
GameState stateAt( Game game, const Play& play, double t )
{
	GameState s;
	switch( game )
	{
	case Game::Slots:
		for( int i = 0; i < play.slots.request.reels; ++i )
			s.values.push_back( play.slots.Position( i, t ) );
		break;
	case Game::Roulette:
	{
		V3 b;
		if( play.roulette.Ball( t, b ) )
		{
			//By its sine and cosine: an angle near pi must not read as a jump.
			const double inRing = std::atan2( b.y, b.x ) - play.roulette.PaintAngle( t );
			s.values = { std::cos( inRing ), std::sin( inRing ), std::hypot( b.x, b.y ), b.z };
		}
		break;
	}
	case Game::MoneyWheel: s.values = { play.wheel.PaintAngle( t ), play.wheel.Clapper( t ) }; break;
	case Game::Craps:
		for( int i = 0; i < 2; ++i )
		{
			V3 x;
			M3 r;
			if( play.craps.DieAt( i, t, x, r ) )
				s.values.insert( s.values.end(), { x.x, x.y, x.z, r.m[ 0 ][ 0 ], r.m[ 1 ][ 1 ], r.m[ 2 ][ 2 ], r.m[ 0 ][ 1 ] } );
		}
		break;
	case Game::Lottery:
		for( const lottery::BallState& b : play.lottery.Balls( t ) )
			s.values.insert( s.values.end(), { b.x.x, b.x.y, b.x.z } );
		break;
	default: break;
	}
	return s;
}

Play makePlay( Game game, double duration, uint32_t seed, bool noWarp, std::shared_ptr< const wheel::Face > face = nullptr )
{
	Play p;
	p.game = game;
	switch( game )
	{
	case Game::Slots:
	{
		slots::Request r;
		r.seed = seed, r.duration = duration;
		p.slots = slots::MakePlan( r );
		break;
	}
	case Game::Roulette:
	{
		roulette::Request r;
		r.seed = seed, r.duration = duration, r.noWarp = noWarp;
		p.roulette = roulette::MakePlan( r );
		break;
	}
	case Game::MoneyWheel:
	{
		wheel::Request r;
		r.seed = seed, r.duration = duration, r.noWarp = noWarp;
		r.stiffness = ClapperFromParam( 0.23f );
		r.face      = face;
		p.wheel     = wheel::MakePlan( r );
		break;
	}
	case Game::Craps:
	{
		craps::Request r;
		r.seed = seed, r.duration = duration, r.noWarp = noWarp;
		p.craps = craps::MakePlan( r );
		break;
	}
	case Game::Lottery:
	{
		lottery::Request r;
		r.seed = seed, r.duration = duration, r.noWarp = noWarp;
		r.air = AirFromParam( 0.43f );
		p.lottery = lottery::MakePlan( r );
		break;
	}
	default: break;
	}
	return p;
}

int runDuration( const Perturb& perturb )
{
	std::printf( "\n=== duration: every game at rest at exactly Spin Time, still moving a frame before\n" );
	const Game games[] = { Game::Slots, Game::Roulette, Game::MoneyWheel, Game::Craps, Game::Lottery };
	const char* names[] = { "slots", "roulette", "money wheel", "craps", "lottery" };
	for( int g = 0; g < 5; ++g )
	{
		int wrongEnd = 0, notMoving = 0, notStill = 0, plays = 0;
		double warpLo = 1e9, warpHi = 0.0, worstEase = 1.0;
		std::string warps;
		for( double D : { 3.0, 6.0, 12.0 } )
			for( uint32_t seed = 1; seed <= 3; ++seed )
			{
				const Play p = makePlay( games[ g ], D, seed, perturb.noWarp && games[ g ] != Game::Slots );
				++plays;
				const Playback& clock = p.Clock();
				wrongEnd += std::fabs( clock.duration - D ) > 1e-9 ? 1 : 0;
				const GameState atEnd = stateAt( games[ g ], p, D ), before = stateAt( games[ g ], p, D - kFrame ), later = stateAt( games[ g ], p, D + 0.75 );
				notMoving += atEnd.Distance( before ) > 1e-9 ? 0 : 1;
				notStill += atEnd.Distance( later ) < 1e-9 ? 0 : 1;
				warps += fmt( " %.0fs:%.2f", D, clock.warp );
				warpLo    = std::min( warpLo, clock.warp );
				warpHi    = std::max( warpHi, clock.warp );
				if( clock.rateStart > 0.0 )
					worstEase = std::min( worstEase, clock.rateEnd / clock.rateStart );
			}
		Check( wrongEnd == 0 && notMoving == 0 && notStill == 0 && worstEase >= 0.65 - 1e-12,
		       fmt( "%s: %d plays of 3, 6 and 12 s: ends at Spin Time (%d not), moving a frame before (%d not), still after (%d not); warp %.2f..%.2f, the ease never below %.2f", names[ g ], plays,
		            wrongEnd, notMoving, notStill, warpLo, warpHi, worstEase ) );
		std::printf( "        warps (simulated seconds per second played):%s\n", warps.c_str() );
	}
	//The money wheel of N segments (jackpot#1): P = N round( 54 / N ) pegs,
	//37 to 72, each meeting Spin Time as the 54 does.
	for( int n : { 2, 8, 24, 36, 37 } )
	{
		auto face = std::make_shared< const wheel::Face >( wheel::BigSix( n ) );
		int wrongEnd = 0, notMoving = 0, notStill = 0, plays = 0;
		double warpLo = 1e9, warpHi = 0.0, worstEase = 1.0;
		std::string warps;
		for( double D : { 3.0, 6.0, 12.0 } )
			for( uint32_t seed = 1; seed <= 3; ++seed )
			{
				const Play p = makePlay( Game::MoneyWheel, D, seed, perturb.noWarp, face );
				++plays;
				const Playback& clock = p.Clock();
				wrongEnd += std::fabs( clock.duration - D ) > 1e-9 ? 1 : 0;
				const GameState atEnd = stateAt( Game::MoneyWheel, p, D ), before = stateAt( Game::MoneyWheel, p, D - kFrame ), later = stateAt( Game::MoneyWheel, p, D + 0.75 );
				notMoving += atEnd.Distance( before ) > 1e-9 ? 0 : 1;
				notStill += atEnd.Distance( later ) < 1e-9 ? 0 : 1;
				warps += fmt( " %.0fs:%.2f", D, clock.warp );
				warpLo = std::min( warpLo, clock.warp );
				warpHi = std::max( warpHi, clock.warp );
				if( clock.rateStart > 0.0 )
					worstEase = std::min( worstEase, clock.rateEnd / clock.rateStart );
			}
		const int m = wheel::PegsPerSegment( n );
		Check( wrongEnd == 0 && notMoving == 0 && notStill == 0 && worstEase >= 0.65 - 1e-12,
		       fmt( "money wheel of %d segments (%d pegs): %d plays of 3, 6 and 12 s: ends at Spin Time (%d not), moving a frame before (%d not), still after (%d not); warp %.2f..%.2f, "
		            "the ease never below %.2f",
		            n, n * m, plays, wrongEnd, notMoving, notStill, warpLo, warpHi, worstEase ) );
		std::printf( "        warps (simulated seconds per second played):%s\n", warps.c_str() );
	}
	//Land On Beat and Bar: the wait ends on the boundary, at least Spin Time away.
	{
		int off = 0, n = 0;
		for( double bpm : { 90.0, 120.0, 128.0, 174.0 } )
			for( double phase : { 0.0, 0.13, 0.5, 0.99 } )
				for( bool bar : { false, true } )
					for( double lead : { 1.0, 4.0 } )
					{
						Transport tr;
						tr.SetBeatInfo( bpm, phase );
						tr.Advance( 0.0 );
						const double wait   = tr.SecondsToNext( bar, lead );
						const double period = bar ? tr.BarSeconds() : tr.BeatSeconds();
						const double pos    = ( bar ? phase : std::fmod( phase * 4.0, 1.0 ) ) + wait / period;
						off += ( std::fabs( pos - std::round( pos ) ) > 1e-9 || wait < lead || wait >= lead + period ) ? 1 : 0;
						++n;
					}
		Check( off == 0, fmt( "Land On Beat and Bar: %d waits, every one ends on a boundary, the first at least Spin Time away (%d not)", n, off ) );
	}
	return Verdict();
}

//===========================================================================
// --defaults, --names, --determinism
//===========================================================================
int runDefaults( const Perturb& perturb )
{
	std::printf( "\n=== defaults: a three-reel fruit machine in a dark room, showering on a win\n" );
	for( bool effect : { false, true } )
	{
		JackpotPlugin plugin( effect );
		const Game want = perturb.defaultsShifted ? Game::Roulette : Game::Slots;
		const bool ok = plugin.CurrentGame() == want && std::fabs( SpinTimeFromParam( plugin.GetFloatParameter( PT_SPIN_TIME ) ) - 4.0 ) < 1e-4
		                && OptionIndex( plugin.GetFloatParameter( PT_RESULT ), 6 ) == static_cast< int >( Result::Random )
		                && OptionIndex( plugin.GetFloatParameter( PT_REELS ), 2 ) == 0 && OptionIndex( plugin.GetFloatParameter( PT_SHOWER ), 4 ) == static_cast< int >( ShowerWhen::OnWin )
		                && OptionIndex( plugin.GetFloatParameter( PT_BACKDROP ), 3 ) == static_cast< int >( Backdrop::Dark )
		                && std::fabs( ZoomFromParam( plugin.GetFloatParameter( PT_ZOOM ) ) - 1.0 ) < 0.01 && ( !effect || plugin.GetFloatParameter( PT_MIX ) == 1.0f )
		                && plugin.GetFloatParameter( PT_SEGMENTS ) == 54.0f && std::string( plugin.GetTextParameter( PT_WHEEL_FILE ) ).empty()
		                && OptionIndex( plugin.GetFloatParameter( PT_LINES ), 2 ) == static_cast< int >( wheel::Lines::Random )
		                && OptionIndex( plugin.GetFloatParameter( PT_SHORT_FILE ), 2 ) == static_cast< int >( wheel::ShortFile::Repeat );
		Check( ok, fmt( "%s: Slots, 4 s, Random, 3 reels, shower On Win, Dark, Zoom 1; the money wheel 54 segments, no file, Lines Random, Short File Repeat%s", effect ? "Over" : "source",
		                effect ? ", Mix 1" : "" ) );
	}
	return Verdict();
}

int runNames( const Perturb& )
{
	std::printf( "\n=== names: what a host and an OSC address see, and the groups a host draws\n" );
	for( bool effect : { false, true } )
	{
		JackpotPlugin plugin( effect );
		std::set< std::string > seen;
		int clashes = 0, slashes = 0, emptyElements = 0;
		for( unsigned int i = 0; i < plugin.ParamCount(); ++i )
		{
			std::string name = plugin.GetParamName( i );
			slashes += name.find( '/' ) != std::string::npos ? 1 : 0;
			std::string key;
			for( char c : name )
				if( c != ' ' )
					key += static_cast< char >( std::tolower( static_cast< unsigned char >( c ) ) );
			clashes += seen.insert( key ).second ? 0 : 1;
			if( plugin.GetParamType( i ) == FF_TYPE_OPTION )
				for( unsigned int e = 0; e < plugin.GetNumParamElements( i ); ++e )
				{
					const char* element = plugin.GetParamElementName( i, e );
					emptyElements += ( element == nullptr || element[ 0 ] == '\0' ) ? 1 : 0;
				}
		}
		const int symbols = static_cast< int >( plugin.GetNumParamElements( PT_SYMBOLS ) );
		Check( clashes == 0 && slashes == 0 && emptyElements == 0 && symbols == ( effect ? 3 : 2 ),
		       fmt( "%s: %u parameters, unique as Arena addresses them (%d clash), no '/' (%d), no empty option (%d), Symbols has %d (Clip on the effect only)", effect ? "Over" : "source",
		            plugin.ParamCount(), clashes, slashes, emptyElements, symbols ) );
		//The groups, as Resolume draws them: one per run of consecutive ids
		//that share a name, so a name in two runs is two groups. Game and Play
		//are in none, so Play is at the top with every group closed (jackpot#2).
		std::set< std::string > ended;
		std::string runs, previous;
		int split = 0;
		for( unsigned int i = 0; i < plugin.ParamCount(); ++i )
		{
			const std::string group = plugin.GetParamGroup( i );
			if( group != previous && !previous.empty() )
				ended.insert( previous );
			if( !group.empty() && group != previous )
			{
				split += ended.count( group ) > 0 ? 1 : 0;
				runs += ( runs.empty() ? "" : ", " ) + group;
			}
			previous = group;
		}
		const bool topLevel = plugin.GetParamGroup( PT_GAME ).empty() && plugin.GetParamGroup( PT_PLAY ).empty() && plugin.GetParamGroup( PT_SPIN_TIME ) == "Game"
		                      && plugin.GetParamGroup( PT_INTERVAL ) == "Game";
		Check( topLevel && split == 0,
		       fmt( "%s: Game and Play in no group, at the top (%s), Spin Time to Interval the Game group; every group one run of ids (%d split): %s", effect ? "Over" : "source",
		            topLevel ? "yes" : "NO", split, runs.c_str() ) );
	}
	return Verdict();
}

int runDeterminism( const Perturb& perturb )
{
	std::printf( "\n=== determinism: the same request is the same play, to the bit\n" );
	const Game games[] = { Game::Slots, Game::Roulette, Game::MoneyWheel, Game::Craps, Game::Lottery };
	const char* names[] = { "slots", "roulette", "money wheel", "craps", "lottery" };
	for( int g = 0; g < 5; ++g )
	{
		const Play a = makePlay( games[ g ], 5.0, 3, false ), b = makePlay( games[ g ], 5.0, 3, false );
		const Play c = makePlay( games[ g ], 5.0, perturb.determinismSeeds ? 3 : 4, false );
		bool same = a.Result().text == b.Result().text && a.Clock().natural == b.Clock().natural;
		bool differ = false;
		for( double t = 0.0; t <= 5.0; t += 0.25 )
		{
			same   = same && stateAt( games[ g ], a, t ) == stateAt( games[ g ], b, t );
			differ = differ || !( stateAt( games[ g ], a, t ) == stateAt( games[ g ], c, t ) );
		}
		Check( same && differ, fmt( "%s: seed 3 twice is one play (%s); seed 4 is another (%s)", names[ g ], same ? "yes" : "NO", differ ? "yes" : "NO" ) );
	}
	{
		auto face = std::make_shared< const wheel::Face >( wheel::FromFile( contentsOf( numberedValues( 30 ) ), 24, wheel::Lines::Random, wheel::ShortFile::Repeat, 7 ) );
		const Play a = makePlay( Game::MoneyWheel, 5.0, 3, false, face ), b = makePlay( Game::MoneyWheel, 5.0, 3, false, face );
		const Play c = makePlay( Game::MoneyWheel, 5.0, perturb.determinismSeeds ? 3 : 4, false, face );
		bool same = a.Result().text == b.Result().text && a.Clock().natural == b.Clock().natural, differ = false;
		for( double t = 0.0; t <= 5.0; t += 0.25 )
		{
			same   = same && stateAt( Game::MoneyWheel, a, t ) == stateAt( Game::MoneyWheel, b, t );
			differ = differ || !( stateAt( Game::MoneyWheel, a, t ) == stateAt( Game::MoneyWheel, c, t ) );
		}
		Check( same && differ, fmt( "money wheel of 24 from a file: seed 3 twice is one play (%s); seed 4 is another (%s)", same ? "yes" : "NO", differ ? "yes" : "NO" ) );
	}
	return Verdict();
}

//===========================================================================
// The picture checks (GL).
//===========================================================================
/// The id picture's G channel at a world point: the number painted there.
int idAt( const Floats& img, const JackpotPlugin::Camera& cam, V3 p )
{
	const V3 at = cam.Project( p );
	const int x = static_cast< int >( std::floor( at.x ) ), y = static_cast< int >( std::floor( at.y ) );
	if( at.z <= 0.0 || x < 0 || y < 0 || x >= cam.width || y >= cam.height )
		return -1;
	return static_cast< int >( std::lround( img[ ( static_cast< size_t >( y ) * cam.width + x ) * 4 + 1 ] * 64.0f ) );
}

int runRouletteReadback( const Perturb& perturb )
{
	std::printf( "\n=== roulette readback: the number painted under the ball and beside it, read from the picture\n" );
	for( const auto& size : { std::pair< int, int > { 640, 360 }, std::pair< int, int > { 320, 180 } } )
		for( RouletteWheel wheel : { RouletteWheel::European, RouletteWheel::American } )
		{
			Rig rig;
			if( !rig.Init( size.first, size.second ) )
				return 1;
			rig.plugin.Flags().noShift = perturb.noShift;
			setGame( rig, Game::Roulette );
			rig.Set( PT_WHEEL, static_cast< float >( wheel ) );
			rig.Set( PT_RESULT, static_cast< float >( Result::Fixed ) );
			rig.Set( PT_SPIN_TIME, ParamFromSpinTime( 4.0 ) );
			int read = 0, wrong = 0;
			const int asks[] = { 0, 17, 32, 5, wheel == RouletteWheel::American ? 37 : 26 };
			for( int n : asks )
			{
				rig.Set( PT_FIXED_NUMBER, static_cast< float >( n ) );
				rig.plugin.SetFlatForTest( 0 );
				if( !rig.PlayToRest( 30 ) )
					return 1;
				rig.plugin.SetFlatForTest( 2 );
				rig.Render( 1 );
				const Floats img = rig.Output();
				const roulette::Plan& p = rig.plugin.CurrentPlay().roulette;
				V3 ball;
				p.Ball( rig.plugin.PlaybackSeconds(), ball );
				const double a = std::atan2( ball.y, ball.x );
				const JackpotPlugin::Camera& cam = rig.plugin.LastCamera();
				//The pocket's floor under the ball, and the number band beside it.
				const int floorReads = idAt( img, cam, { ball.x, ball.y, -roulette::kPocketDepth } );
				const double rBand   = 0.5 * ( roulette::kPocketOut + roulette::kRotorOut );
				const int bandReads  = idAt( img, cam, { rBand * std::cos( a ), rBand * std::sin( a ), roulette::kApronSlope * ( rBand - roulette::kPocketOut ) } );
				read += 2;
				wrong += ( floorReads != n ) + ( bandReads != n );
			}
			Check( wrong == 0, fmt( "%dx%d %s: %d numbers read, %d wrong", rig.width, rig.height, wheel == RouletteWheel::European ? "European" : "American", read, wrong ) );
		}
	return Verdict();
}

/// The id picture of the money wheel: the segment under the clapper.
int runWheelReadback( const Perturb& perturb )
{
	std::printf( "\n=== money wheel readback: the segment under the clapper, read from the picture\n" );
	for( const auto& size : { std::pair< int, int > { 640, 360 }, std::pair< int, int > { 320, 180 } } )
	{
		Rig rig;
		if( !rig.Init( size.first, size.second ) )
			return 1;
		rig.plugin.Flags().noShift = perturb.noShift;
		setGame( rig, Game::MoneyWheel );
		rig.Set( PT_RESULT, static_cast< float >( Result::Fixed ) );
		rig.Set( PT_SPIN_TIME, ParamFromSpinTime( 5.0 ) );
		int read = 0, wrong = 0;
		for( int bet : { 1, 2, 5, 10, 20, 40, 45 } )
		{
			rig.Set( PT_FIXED_NUMBER, static_cast< float >( bet ) );
			rig.plugin.SetFlatForTest( 0 );
			if( !rig.PlayToRest( 30 ) )
				return 1;
			rig.plugin.SetFlatForTest( 2 );
			rig.Render( 1 );
			const Floats img = rig.Output();
			//Just inside the pegs, straight below the clapper: kWheel's canvas
			//(the hub at (0, -0.035), 0.46 canvas units a metre).
			const double zoom = ZoomFromParam( rig.plugin.GetFloatParameter( PT_ZOOM ) );
			const double cy   = -0.035 + 0.46 * 0.78;
			const int x = rig.width / 2, y = static_cast< int >( std::floor( cy * rig.height * zoom + 0.5 * rig.height ) );
			const int value = static_cast< int >( std::lround( img[ ( static_cast< size_t >( y ) * rig.width + x ) * 4 + 1 ] * 64.0f ) );
			++read;
			wrong += value != bet ? 1 : 0;
		}
		Check( wrong == 0, fmt( "%dx%d: %d results read under the clapper, %d wrong", rig.width, rig.height, read, wrong ) );
	}
	//jackpot#1: wheels from a file, 2 to 54 segments, Fixed Number a line.
	const std::string path = writeScratch( "readback.txt", "*ONE\nTWO\n%THREE\nFOUR\n$5\nSIX\n*SEVEN\nEIGHT\nNINE\n%TEN\n11\nTWELVE\n" );
	for( const auto& size : { std::pair< int, int > { 640, 360 }, std::pair< int, int > { 320, 180 } } )
	{
		Rig rig;
		if( !rig.Init( size.first, size.second ) )
			return 1;
		rig.plugin.Flags().noShift = perturb.noShift;
		setGame( rig, Game::MoneyWheel );
		rig.Set( PT_RESULT, static_cast< float >( Result::Fixed ) );
		rig.Set( PT_SPIN_TIME, ParamFromSpinTime( 5.0 ) );
		rig.Set( PT_LINES, static_cast< float >( wheel::Lines::InOrder ) );
		rig.plugin.SetTextParameter( PT_WHEEL_FILE, path.c_str() );
		int read = 0, wrong = 0;
		std::string seen;
		for( int n : { 2, 8, 24, 54 } )
		{
			rig.Set( PT_SEGMENTS, static_cast< float >( n ) );
			for( int line : { 1, 2, n >= 8 ? 7 : 1 } )
			{
				rig.Set( PT_FIXED_NUMBER, static_cast< float >( line ) );
				rig.plugin.SetFlatForTest( 0 );
				if( !rig.PlayToRest( 30 ) )
					return 1;
				rig.plugin.SetFlatForTest( 2 );
				rig.Render( 1 );
				const Floats img  = rig.Output();
				const double zoom = ZoomFromParam( rig.plugin.GetFloatParameter( PT_ZOOM ) );
				const double cy   = -0.035 + 0.46 * 0.78;
				const int x = rig.width / 2, y = static_cast< int >( std::floor( cy * rig.height * zoom + 0.5 * rig.height ) );
				const int j = static_cast< int >( std::lround( img[ ( static_cast< size_t >( y ) * rig.width + x ) * 4 ] * 64.0f ) );
				const wheel::Plan& p    = rig.plugin.CurrentPlay().wheel;
				const wheel::Face& face = p.WheelFace();
				++read;
				const bool ok = face.Count() == n && j >= 0 && j < n && face.segment[ static_cast< size_t >( j ) ].line == line && j == p.Shown();
				wrong += ok ? 0 : 1;
				seen += fmt( " %d:%d", n, line );
			}
		}
		Check( wrong == 0, fmt( "%dx%d, wheels from a file: %d Fixed lines read under the clapper (segments:line%s), %d wrong", rig.width, rig.height, read, seen.c_str(), wrong ) );
	}
	return Verdict();
}

//===========================================================================
// jackpot#1: the Wheel File, Segments, Lines and Short File.
//===========================================================================
//---------------------------------------------------------------------------
// --wheel-file: what a file becomes.
//---------------------------------------------------------------------------
int runWheelFile( const Perturb& perturb )
{
	std::printf( "\n=== wheel file: what a file becomes, by path and by encoding, and what falls back (jackpot#1)\n" );
	wheel::ReadTestFlags rf;
	rf.keepBomAndCr = perturb.keepBomAndCr;
	rf.noMarkers    = perturb.noMarkers;

	struct Case
	{
		const char* what;
		std::string bytes;
		std::string want;
		std::string encoding;
	};
	std::string be = "\xFE\xFF";
	for( char16_t u : std::u16string( u"*Café\n%x\n" ) )
	{
		be.push_back( static_cast< char >( u >> 8 ) );
		be.push_back( static_cast< char >( u & 0xFF ) );
	}
	const std::string ansiWant = "1 CAFE|2 CREME BRULEE|3 QUOTED - DASH|4*OLFASS|";
	const std::vector< Case > cases = {
		{ "LF, markers, a blank line", "$5\n*JACKPOT\n%JOKER\n\nfree beer\n", "1 $5|2*JACKPOT|3%JOKER|5 FREE BEER|", "UTF-8" },
		{ "bom-crlf.txt (a BOM, CRLF, blank lines)", readBytes( fixturePath( "bom-crlf.txt" ) ), "1*JACKPOT|2 $5|4 FREE BEER|6%JOKER|", "UTF-8 with a BOM" },
		{ "CR alone ends a line", "*A\r\rb\r", "1*A|3 B|", "UTF-8" },
		{ "cp1252.txt (not UTF-8)", readBytes( fixturePath( "cp1252.txt" ) ), ansiWant, "Windows-1252 (it is not UTF-8)" },
		{ "utf16.txt (UTF-16 LE, a BOM)", readBytes( fixturePath( "utf16.txt" ) ), ansiWant, "UTF-16 LE" },
		{ "UTF-16 BE, a BOM", be, "1*CAFE|2%X|", "UTF-16 BE" },
		{ "emoji.txt", readBytes( fixturePath( "emoji.txt" ) ), "1 #1|2 #2|3 #3|4*#10|5 #5|6 #6|7%#11|8 CHERRY PIE|9 |10 $5|11 #2|12 BAR|", "UTF-8" },
		{ "outside the type", "50% OFF & MORE?\n£5\n‘Hi’ – there…\n**DOUBLE\n  A \t  B  \nWürst ŁÓDŹ Œuvre ß\n🍒🍒\n7\xE2\x83\xA3\n",
		  "1 50 OFF MORE|2 5|3 'HI' - THERE...|4*DOUBLE|5 A B|6 WURST LODZ OEUVRE SS|7 |8 #10|", "UTF-8" },
	};
	int wrong = 0;
	for( const Case& c : cases )
	{
		bool ok = false;
		std::string why;
		const wheel::FileContents got = parseBytes( c.bytes, rf, ok, why );
		const std::string seen        = describeEntries( got );
		if( !ok || seen != c.want || got.encoding != c.encoding )
		{
			++wrong;
			std::printf( "        %s:\n          want %s (%s)\n          got  %s (%s)%s\n", c.what, c.want.c_str(), c.encoding.c_str(), seen.c_str(), got.encoding.c_str(),
			             ok ? "" : ( " refused: " + why ).c_str() );
		}
	}
	//By path, from the fixture with a non-ASCII name.
	{
		wheel::FileContents got;
		std::string why;
		const bool ok = wheel::LoadWheelFile( fixturePath( "glücksrad.txt" ), got, why );
		const std::string want = "1*HAUPTGEWINN|2 NIETE|3%FREILOS|4 5|5 UBERRASCHUNG|";
		if( !ok || describeEntries( got ) != want )
		{
			++wrong;
			std::printf( "        glücksrad.txt: got %s %s\n", describeEntries( got ).c_str(), why.c_str() );
		}
	}
	Check( wrong == 0, fmt( "%zu texts as expected: markers stripped, blank lines skipped but counted, LF/CRLF/CR, a BOM, UTF-16 LE and BE, Windows-1252, the seven emoji alone, "
	                        "lowercase and accents folded, the rest dropped (%d wrong)",
	                        cases.size() + 1, wrong ) );

	//What is refused, and says why.
	{
		struct Refusal
		{
			const char* what;
			std::string path;
			const char* says;
		};
		std::string big( wheel::kMaxFileBytes + 4096, 'A' );
		for( size_t i = 80; i < big.size(); i += 81 )
			big[ i ] = '\n';
		std::string control( 300, '\x01' );
		control += "A\n";
		const std::vector< Refusal > refusals = {
			{ "broken.txt (a PNG)", fixturePath( "broken.txt" ), "not a text file" },
			{ "control characters", writeScratch( "control.txt", control ), "control characters" },
			{ "an empty file", writeScratch( "empty.txt", "" ), "is empty" },
			{ "only blank lines", writeScratch( "blank.txt", "\n  \n\t\r\n" ), "no values" },
			{ "past 1 MB", writeScratch( "big.txt", big ), "larger than 1 MB" },
			{ "no such file", scratchDir() + "/no such wheel.txt", "cannot be opened" },
		};
		int missed = 0;
		std::string said;
		for( const Refusal& r : refusals )
		{
			wheel::FileContents got;
			std::string why;
			const bool ok = wheel::LoadWheelFile( r.path, got, why );
			if( ok || why.find( r.says ) == std::string::npos )
			{
				++missed;
				std::printf( "        %s: %s '%s'\n", r.what, ok ? "accepted" : "refused, but saying", why.c_str() );
			}
			said += std::string( said.empty() ? "" : "; " ) + why;
		}
		Check( missed == 0, fmt( "%zu files refused with the reason (%d not): %s", refusals.size(), missed, said.c_str() ) );
	}
	//The caps.
	{
		std::string many;
		for( int i = 1; i <= 1500; ++i )
			many += "V" + std::to_string( i ) + "\n";
		bool ok = false;
		std::string why;
		const wheel::FileContents got = parseBytes( many, rf, ok, why );
		const bool capped             = ok && got.entries.size() == static_cast< size_t >( wheel::kMaxValues ) && got.entries.back().line == wheel::kMaxValues && !got.notes.empty()
		                    && got.notes[ 0 ].find( "500 values" ) != std::string::npos;
		Check( capped, fmt( "1,500 lines: the first %zu values kept, the last of them line %d, and a note for the log ('%s')", got.entries.size(),
		                    got.entries.empty() ? 0 : got.entries.back().line, got.notes.empty() ? "" : got.notes[ 0 ].c_str() ) );
	}
	//A path that is not ASCII: through the file system here, and through the
	//UTF-16 conversion Windows opens it with.
	{
		const std::string name = "Glücksrad – колесо 🍒.txt";
		const std::string path = writeScratch( name, "*A\nb\n" );
		wheel::FileContents got;
		std::string why;
		const bool read = wheel::LoadWheelFile( path, got, why ) && describeEntries( got ) == "1*A|2 B|";

		const std::string windows  = "C:\\Shows\\Glücksrad – колесо 🍒.txt";
		const std::u16string want = u"C:\\Shows\\Glücksrad – колесо 🍒.txt";
		std::u16string wide;
		const bool converted = perturb.widenBytes ? ( wide = files::WidenBytesForTest( windows ), true ) : files::Utf8ToUtf16( windows, wide );
		int refused = 0;
		const char* const bad[] = { "\xC0\xAF", "\xED\xA0\x80", "\xE2\x82", "\xF4\x90\x80\x80", "\x80" };
		for( const char* b : bad )
		{
			std::u16string out;
			refused += perturb.widenBytes ? 0 : ( files::Utf8ToUtf16( b, out ) ? 0 : 1 );
		}
		Check( read && converted && wide == want && refused == 5,
		       fmt( "a non-ASCII path: '%s' read here (%s); as UTF-16, %zu code units %s the compiler's own u\"\" literal (%zu); overlong, surrogate, truncated, past U+10FFFF and stray bytes "
		            "refused (%d of 5)",
		            name.c_str(), read ? "yes" : "NO", wide.size(), wide == want ? "match" : "DO NOT match", want.size(), refused ) );
	}
	//The plugin: the default the SDK pushes, a file, a missing one, a broken
	//one, none -- each falls back to the Big Six and says why.
	{
		JackpotPlugin plugin( false );
		plugin.SetSynchronousForTest( true );
		plugin.SetFloatParameter( PT_GAME, static_cast< float >( Game::MoneyWheel ) );
		const bool pushed = plugin.SetTextParameter( PT_WHEEL_FILE, "" ) == FF_SUCCESS && std::string( plugin.GetTextParameter( PT_WHEEL_FILE ) ).empty();
		plugin.TickForTest( kFrame );
		const bool bigSix = plugin.WheelFaceForTest() == wheel::DefaultFace() && !plugin.WheelFileLoaded();
		const std::string prizes = fixturePath( "prizes.txt" );
		plugin.SetTextParameter( PT_WHEEL_FILE, prizes.c_str() );
		plugin.TickForTest( kFrame );
		const auto face   = plugin.WheelFaceForTest();
		const bool loaded = plugin.WheelFileLoaded() && face->fromFile && face->Count() == wheel::kSegments && std::string( plugin.GetTextParameter( PT_WHEEL_FILE ) ) == prizes;
		auto fallsBack    = [ & ]( const std::string& path, const char* says ) {
			plugin.SetTextParameter( PT_WHEEL_FILE, path.c_str() );
			plugin.TickForTest( kFrame );
			return plugin.WheelFaceForTest() == wheel::DefaultFace() && plugin.WheelFileStatus().find( says ) != std::string::npos;
		};
		const bool missing = fallsBack( scratchDir() + "/gone.txt", "cannot be opened" );
		const bool broken  = fallsBack( fixturePath( "broken.txt" ), "not a text file" );
		plugin.SetTextParameter( PT_WHEEL_FILE, "" );
		plugin.TickForTest( kFrame );
		const bool cleared = plugin.WheelFaceForTest() == wheel::DefaultFace() && plugin.WheelFileStatus().empty();
		//Values the type cannot print, and a path set again.
		bool okC = false, okM = false;
		std::string whyC, whyM;
		const wheel::FileContents cyr = parseBytes( "ПРИВЕТ\nМИР\n", rf, okC, whyC ), mixed = parseBytes( "A\nМИР\n", rf, okM, whyM );
		auto noted = []( const wheel::FileContents& c, const char* says ) {
			for( const std::string& n : c.notes )
				if( n.find( says ) != std::string::npos )
					return true;
			return false;
		};
		const bool counted = okC && cyr.blank == 2 && noted( cyr, "2 of 2 values have nothing" ) && okM && mixed.blank == 1 && noted( mixed, "1 of 2 values have nothing" );
		plugin.SetTextParameter( PT_WHEEL_FILE, writeScratch( "cyrillic.txt", "ПРИВЕТ\nМИР\n" ).c_str() );
		plugin.TickForTest( kFrame );
		const bool warnedAll = plugin.WheelFileLoaded() && plugin.WheelFileWarned() && plugin.WheelFileMessage().find( "every segment is blank" ) != std::string::npos;
		plugin.SetTextParameter( PT_WHEEL_FILE, writeScratch( "mixed.txt", "A\nМИР\n" ).c_str() );
		plugin.TickForTest( kFrame );
		const bool notedSome = plugin.WheelFileLoaded() && !plugin.WheelFileWarned() && plugin.WheelFileMessage().find( "1 of 2 values have nothing" ) != std::string::npos;
		Check( counted && warnedAll && notedSome,
		       fmt( "values the type cannot print (Cyrillic): counted and noted (%s); all of them, loaded with a warning to the log and the host (%s); some, a note (%s)",
		            counted ? "yes" : "NO", warnedAll ? "yes" : "NO", notedSome ? "yes" : "NO" ) );
		{
			JackpotPlugin again( false );
			again.Flags().alwaysReread = perturb.alwaysReread;
			again.SetFloatParameter( PT_GAME, static_cast< float >( Game::MoneyWheel ) );
			const std::string path = writeScratch( "reread.txt", "AAA\nBBB\n" );
			auto choose            = [ & ]() {
				again.SetTextParameter( PT_WHEEL_FILE, path.c_str() );
				again.TickForTest( kFrame );
				return again.WheelFileReads();
			};
			const int first = choose(), same = choose();
			//The same size, another time: an edit.
			writeScratch( "reread.txt", "CCC\nDDD\n" );
			struct timeval later[ 2 ];
			gettimeofday( &later[ 0 ], nullptr );
			later[ 0 ].tv_sec += 10;
			later[ 1 ] = later[ 0 ];
			utimes( path.c_str(), later );
			const int edited = choose();
			const bool newText = again.WheelFaceForTest()->segment[ 0 ].label == "CCC";
			const int sameAgain = choose();
			Check( first == 1 && same == 1 && edited == 2 && newText && sameAgain == 2,
			       fmt( "the same path set again: read only when its size or time has changed (reads after choosing, choosing again, editing, choosing again: %d %d %d %d; "
			            "the edit shows: %s)",
			            first, same, edited, sameAgain, newText ? "yes" : "NO" ) );
		}
		Check( pushed && bigSix && loaded && missing && broken && cleared,
		       fmt( "the plugin: the empty default accepted (%s) and the Big Six (%s); prizes.txt read on the next frame, 54 segments (%s); a missing file (%s) and a broken one (%s) "
		            "fall back to the Big Six and say why; cleared, the Big Six (%s)",
		            pushed ? "yes" : "NO", bigSix ? "yes" : "NO", loaded ? "yes" : "NO", missing ? "yes" : "NO", broken ? "yes" : "NO", cleared ? "yes" : "NO" ) );
	}
	return Verdict();
}

//---------------------------------------------------------------------------
// --wheel-draw: which lines, where, and when they change.
//---------------------------------------------------------------------------
int runWheelDraw( const Perturb& perturb )
{
	std::printf( "\n=== wheel draw: In Order and Random, Short File, the cut, and a draw that stays put from spin to spin\n" );
	wheel::FaceTestFlags ff;
	ff.sattolo = perturb.sattolo;
	const wheel::FileContents eighty = contentsOf( numberedValues( 80 ) );

	//In Order: clockwise from segment 0, so they come past the clapper in order.
	{
		const int n = 24;
		const wheel::Face f = wheel::FromFile( eighty, n, wheel::Lines::InOrder, wheel::ShortFile::Repeat, 0, ff );
		int misplaced = 0;
		for( int k = 0; k < n; ++k )
			misplaced += f.segment[ static_cast< size_t >( ( n - k ) % n ) ].line != k + 1 ? 1 : 0;
		//The wheel turned anticlockwise through a turn: the line under the
		//clapper (the top) each time it changes.
		const double seg = 2.0 * kPi / n;
		int last = -1, steps = 0, outOfOrder = 0;
		for( int i = 0; i <= 4 * n; ++i )
		{
			const double a = ( i + 0.5 ) * seg / 4.0;
			const int j    = static_cast< int >( std::floor( wrapAngle( 0.5 * kPi - a ) / seg ) ) % n;
			const int line = f.segment[ static_cast< size_t >( j ) ].line;
			if( last >= 0 && line != last )
			{
				++steps;
				outOfOrder += line != last % n + 1 ? 1 : 0;
			}
			last = line;
		}
		Check( misplaced == 0 && steps == n && outOfOrder == 0 && f.Count() == n,
		       fmt( "In Order, 80 values on 24 segments: lines 1-24 clockwise from segment 0 (%d misplaced); turned anticlockwise, the clapper meets them 1, 2, 3 ... (%d of %d steps "
		            "out of order)",
		            misplaced, outOfOrder, steps ) );
	}
	//Random: N distinct values, the same for a seed, another for another seed,
	//and a larger Segments adds to the draw rather than redrawing it.
	{
		auto lineSet = []( const wheel::Face& f ) {
			std::set< int > s;
			for( const wheel::Segment& x : f.segment )
				s.insert( x.line );
			return s;
		};
		const wheel::Face a  = wheel::FromFile( eighty, 24, wheel::Lines::Random, wheel::ShortFile::Repeat, 5, ff );
		const wheel::Face a2 = wheel::FromFile( eighty, 24, wheel::Lines::Random, wheel::ShortFile::Repeat, 5, ff );
		const wheel::Face b  = wheel::FromFile( eighty, 24, wheel::Lines::Random, wheel::ShortFile::Repeat, 6, ff );
		const wheel::Face c  = wheel::FromFile( eighty, 25, wheel::Lines::Random, wheel::ShortFile::Repeat, 5, ff );
		const std::set< int > sa = lineSet( a ), sb = lineSet( b ), sc = lineSet( c );
		const bool prefix        = std::includes( sc.begin(), sc.end(), sa.begin(), sa.end() );
		Check( sa.size() == 24 && a == a2 && sa != sb && prefix && sc.size() == 25,
		       fmt( "Random, 80 values on 24: %zu different lines; Seed 5 twice the same wheel (%s); Seed 6 another (%s); 25 segments keep the 24 and add one (%s)", sa.size(),
		            a == a2 ? "yes" : "NO", sa != sb ? "yes" : "NO", prefix ? "yes" : "NO" ) );
	}
	//Fair: over every Seed, each of 30 values is drawn onto a 10-segment wheel
	//a third of the time, and each is as likely on segment 0.
	{
		const wheel::FileContents thirty = contentsOf( numberedValues( 30 ) );
		std::vector< long > drawn( 30, 0 ), first( 30, 0 );
		const int seeds = 10000;
		for( int seed = 0; seed < seeds; ++seed )
		{
			const wheel::Face f = wheel::FromFile( thirty, 10, wheel::Lines::Random, wheel::ShortFile::Repeat, static_cast< uint32_t >( seed ), ff );
			for( const wheel::Segment& s : f.segment )
				++drawn[ static_cast< size_t >( s.line - 1 ) ];
			++first[ static_cast< size_t >( f.segment[ 0 ].line - 1 ) ];
		}
		const double chiDrawn = chiSquare( drawn, std::vector< double >( 30, seeds * 10.0 / 30.0 ) );
		const double chiFirst = chiSquare( first, std::vector< double >( 30, seeds / 30.0 ) );
		Check( chiDrawn < chiSquareCritical( 29 ) && chiFirst < chiSquareCritical( 29 ),
		       fmt( "Random over Seed 0-9999, 30 values on 10: chi-square %.1f over which are drawn, %.1f over which lands on segment 0 (critical %.1f)", chiDrawn, chiFirst,
		            chiSquareCritical( 29 ) ) );
	}
	//Short File, and the cut.
	{
		const wheel::FileContents three = contentsOf( "*WIN\nLOSE\n%MAYBE\n" ), one = contentsOf( "ONLY\n" );
		const wheel::Face repeat = wheel::FromFile( three, 12, wheel::Lines::InOrder, wheel::ShortFile::Repeat, 0, ff );
		const wheel::Face fewer  = wheel::FromFile( three, 12, wheel::Lines::InOrder, wheel::ShortFile::Fewer, 0, ff );
		const wheel::Face single = wheel::FromFile( one, 12, wheel::Lines::InOrder, wheel::ShortFile::Fewer, 0, ff );
		const wheel::Face shuffled = wheel::FromFile( three, 12, wheel::Lines::Random, wheel::ShortFile::Repeat, 3, ff );
		const wheel::Face enough   = wheel::FromFile( eighty, 24, wheel::Lines::InOrder, wheel::ShortFile::Fewer, 0, ff );
		int cycled = 0;
		for( int k = 0; k < 12; ++k )
			cycled += repeat.segment[ static_cast< size_t >( ( 12 - k ) % 12 ) ].line == k % 3 + 1 ? 1 : 0;
		std::map< int, int > times;
		for( const wheel::Segment& s : shuffled.segment )
			++times[ s.line ];
		const bool even = times.size() == 3 && times[ 1 ] == 4 && times[ 2 ] == 4 && times[ 3 ] == 4;
		Check( repeat.Count() == 12 && cycled == 12 && fewer.Count() == 3 && faceLines( fewer ) == std::vector< int > { 1, 3, 2 } && single.Count() == 2
		           && single.segment[ 0 ].line == 1 && single.segment[ 1 ].line == 1 && shuffled.Count() == 12 && even && enough.Count() == 24,
		       fmt( "Short File, 3 values on 12: Repeat, 12 segments cycling 1 2 3 (%d of 12); Fewer Segments, %d; one value, %d (at least 2); Random and Repeat, each value 4 times "
		            "(%s); 80 values, Fewer changes nothing (%d)",
		            cycled, fewer.Count(), single.Count(), even ? "yes" : "NO", enough.Count() ) );

		const std::string longLine = "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789ABCD";
		const wheel::FileContents longOne = contentsOf( longLine + "\n" );
		std::string cuts;
		bool allCut = true;
		for( int n : { 2, 3, 8, 12, 24, 54 } )
		{
			const wheel::Face f = wheel::FromFile( longOne, n, wheel::Lines::InOrder, wheel::ShortFile::Repeat, 0, ff );
			const size_t got    = f.segment[ 0 ].label.size();
			allCut              = allCut && got == static_cast< size_t >( wheel::MaxLabelChars( n ) ) && f.segment[ 0 ].board.size() == static_cast< size_t >( wheel::kMaxLabel );
			cuts += fmt( " %d:%zu", n, got );
		}
		Check( allCut, fmt( "a 40-character line cut for the segments (segments:characters)%s; the result board keeps %d", cuts.c_str(), wheel::kMaxLabel ) );
	}
	//Through the plugin: the draw holds from spin to spin, changes with Seed
	//(and back), keeps its places when the lines' text is edited, and the
	//file re-read when it is chosen again.
	{
		JackpotPlugin plugin( false );
		plugin.SetSynchronousForTest( true );
		plugin.Flags().drawPerSpin = perturb.drawPerSpin;
		const std::string path     = writeScratch( "draw.txt", numberedValues( 80 ) );
		plugin.SetFloatParameter( PT_GAME, static_cast< float >( Game::MoneyWheel ) );
		plugin.SetFloatParameter( PT_SEGMENTS, 24.0f );
		plugin.SetFloatParameter( PT_SEED, 5.0f );
		plugin.SetFloatParameter( PT_SPIN_TIME, ParamFromSpinTime( 2.0 ) );
		plugin.SetTextParameter( PT_WHEEL_FILE, path.c_str() );
		plugin.TickForTest( kFrame );
		plugin.TickForTest( kFrame );
		const std::vector< std::string > first = faceLabels( *plugin.WheelFaceForTest() );
		int plays = 0, moved = 0;
		for( int i = 0; i < 6; ++i )
		{
			const int rests = plugin.RestsSeen();
			plugin.SetFloatParameter( PT_PLAY, 1.0f );
			plugin.SetFloatParameter( PT_PLAY, 0.0f );
			for( int f = 0; f < 1200 && plugin.RestsSeen() == rests; ++f )
				plugin.TickForTest( kFrame );
			plugin.TickForTest( kFrame );
			++plays;
			moved += faceLabels( plugin.CurrentPlay().wheel.WheelFace() ) != first || faceLabels( *plugin.WheelFaceForTest() ) != first ? 1 : 0;
		}
		//Seed 6 straight after a landing: the next play's wheel at once, the
		//one on screen once the result has had its kBannerFor.
		plugin.SetFloatParameter( PT_SEED, 6.0f );
		plugin.TickForTest( kFrame );
		const std::vector< std::string > seed6 = faceLabels( *plugin.WheelFaceForTest() );
		const bool held = faceLabels( plugin.CurrentPlay().wheel.WheelFace() ) == first;
		for( int f = 0; f < static_cast< int >( std::ceil( ( kBannerFor + 0.1 ) * 60.0 ) ); ++f )
			plugin.TickForTest( kFrame );
		const bool redrawn = seed6 != first && held && faceLabels( plugin.CurrentPlay().wheel.WheelFace() ) == seed6;
		plugin.SetFloatParameter( PT_SEED, 5.0f );
		plugin.TickForTest( kFrame );
		const bool back = faceLabels( *plugin.WheelFaceForTest() ) == first;
		//Every line's text edited, the same number of lines: the same places.
		writeScratch( "draw.txt", numberedValues( 80, "X" ) );
		const auto before = plugin.WheelFaceForTest();
		plugin.SetTextParameter( PT_WHEEL_FILE, path.c_str() );
		plugin.TickForTest( kFrame );
		const auto edited = plugin.WheelFaceForTest();
		const bool reread = faceLabels( *edited ) != first && faceLines( *edited ) == faceLines( *before );
		plugin.SetTextParameter( PT_WHEEL_FILE, path.c_str() );
		plugin.TickForTest( kFrame );
		const bool kept = plugin.WheelFaceForTest() == edited;
		Check( plays == 6 && moved == 0 && redrawn && back && reread && kept,
		       fmt( "the plugin, Random on 24 of 80: %d plays on the wheel they started with (%d not); Seed 6 another wheel, painted once the result has had its %.1f s (%s); "
		            "Seed 5 the first again (%s); the "
		            "file edited and chosen again, new text in the same places (%s); chosen again unchanged, the same wheel (%s)",
		            plays, moved, kBannerFor, redrawn ? "yes" : "NO", back ? "yes" : "NO", reread ? "yes" : "NO", kept ? "yes" : "NO" ) );
	}
	//A change while a play is under way, or while its result is up: the spin
	//lands on the wheel it started with and keeps its result (OnRest: the
	//shower, the board, the log) for kBannerFor; then the new wheel. An idle
	//wheel changes at once, and Play always takes the new one.
	{
		struct Way
		{
			const char* name;
			bool synchronous, file;
		};
		const std::string prizes = fixturePath( "prizes.txt" );
		int wrong = 0;
		std::string seen;
		for( const Way& way : { Way { "the Big Six", true, false }, Way { "the Big Six, planned on the worker", false, false }, Way { "prizes.txt", true, true } } )
		{
			JackpotPlugin plugin( false );
			plugin.SetSynchronousForTest( way.synchronous );
			plugin.Flags().faceSwapAtOnce = perturb.faceSwapAtOnce;
			plugin.SetFloatParameter( PT_GAME, static_cast< float >( Game::MoneyWheel ) );
			plugin.SetFloatParameter( PT_RESULT, static_cast< float >( Result::Jackpot ) );
			plugin.SetFloatParameter( PT_SPIN_TIME, ParamFromSpinTime( 2.0 ) );
			if( way.file )
				plugin.SetTextParameter( PT_WHEEL_FILE, prizes.c_str() );
			auto tick = [ & ]( double seconds ) {
				for( int f = 0; f < static_cast< int >( std::lround( seconds * 60.0 ) ); ++f )
				{
					plugin.TickForTest( kFrame );
					if( !way.synchronous )
						std::this_thread::sleep_for( std::chrono::microseconds( 500 ) );
				}
			};
			auto untilRest = [ & ]( int rests ) {
				for( int f = 0; f < 1200 && plugin.RestsSeen() == rests; ++f )
				{
					plugin.TickForTest( kFrame );
					if( !way.synchronous )
						std::this_thread::sleep_for( std::chrono::microseconds( 500 ) );
				}
				return plugin.RestsSeen() > rests;
			};
			auto count   = [ & ]() { return plugin.CurrentPlay().wheel.WheelFace().Count(); };
			auto sinceRest = [ & ]() { return plugin.PlaybackSeconds() - plugin.CurrentPlay().Clock().duration; };
			tick( 2.0 / 60.0 );
			const int was = count();
			//A: Segments changed straight after the press (before a worker's plan
			//comes back) and again mid-spin.
			int rests = plugin.RestsSeen();
			plugin.SetFloatParameter( PT_PLAY, 1.0f );
			plugin.SetFloatParameter( PT_PLAY, 0.0f );
			tick( 1.0 / 60.0 );
			plugin.SetFloatParameter( PT_SEGMENTS, 30.0f );
			tick( 0.5 );
			plugin.SetFloatParameter( PT_SEGMENTS, 24.0f );
			const bool landed   = untilRest( rests );
			const std::string result = plugin.CurrentPlay().Result().text;
			tick( 0.5 );
			const bool showered = !plugin.CurrentShower().Pieces().empty();
			const bool board    = !result.empty() && plugin.BoardText() == result && plugin.CurrentPlay().Result().jackpot;
			tick( kBannerFor - sinceRest() - 0.1 );
			const bool kept = count() == was && plugin.BoardText() == result;
			tick( 0.2 );
			const bool swapped = count() == 24 && plugin.BoardText().empty();
			//B: Segments changed at rest, straight after a landing.
			rests = plugin.RestsSeen();
			plugin.SetFloatParameter( PT_PLAY, 1.0f );
			plugin.SetFloatParameter( PT_PLAY, 0.0f );
			const bool landedB = untilRest( rests );
			const bool on24    = count() == 24;
			const std::string resultB = plugin.CurrentPlay().Result().text;
			plugin.SetFloatParameter( PT_SEGMENTS, 13.0f );
			tick( 1.0 / 60.0 );
			const bool boardB = plugin.BoardText() == resultB && !resultB.empty() && count() == 24;
			tick( kBannerFor - sinceRest() - 0.1 );
			const bool keptB = plugin.BoardText() == resultB && count() == 24;
			tick( 0.2 );
			const bool swappedB = count() == 13;
			//C: idle, a change is painted at once.
			plugin.SetFloatParameter( PT_SEGMENTS, 8.0f );
			tick( 1.0 / 60.0 );
			const bool idleAtOnce = count() == 8;
			//D: a landing, a change, Play at once: the new play has the new wheel.
			rests = plugin.RestsSeen();
			plugin.SetFloatParameter( PT_PLAY, 1.0f );
			plugin.SetFloatParameter( PT_PLAY, 0.0f );
			untilRest( rests );
			const int playsBefore = plugin.PlaysStarted();
			plugin.SetFloatParameter( PT_SEGMENTS, 2.0f );
			plugin.SetFloatParameter( PT_PLAY, 1.0f );
			plugin.SetFloatParameter( PT_PLAY, 0.0f );
			for( int f = 0; f < 600 && plugin.PlaysStarted() == playsBefore; ++f )
				tick( 1.0 / 60.0 );
			const bool playTakes = plugin.PlaysStarted() > playsBefore && count() == 2;
			const bool ok = landed && showered && board && kept && swapped && landedB && on24 && boardB && keptB && swappedB && idleAtOnce && playTakes;
			wrong += ok ? 0 : 1;
			seen += fmt( "; %s: %s (landed %s, shower %s, board '%s' %s, kept %s then the new wheel %s; at rest: %s %s %s; idle %s; Play %s)", way.name, ok ? "yes" : "NO",
			             landed ? "yes" : "NO", showered ? "yes" : "NO", result.c_str(), board ? "yes" : "NO", kept ? "yes" : "NO", swapped ? "yes" : "NO",
			             boardB ? "yes" : "NO", keptB ? "yes" : "NO", swappedB ? "yes" : "NO", idleAtOnce ? "yes" : "NO", playTakes ? "yes" : "NO" );
		}
		Check( wrong == 0, fmt( "Segments changed mid-spin, and again straight after a landing: the spin lands on its own wheel, showers and shows its result for %.1f s, then the new "
		                        "wheel; idle, at once; Play takes the new one%s",
		                        kBannerFor, seen.c_str() ) );
	}
	return Verdict();
}

//---------------------------------------------------------------------------
// --wheel-custom: results on a wheel of N, and only the marked segments win.
//---------------------------------------------------------------------------
int snappedBet( const wheel::Face& f, int bet )
{
	int best = -1;
	for( int v : { 1, 2, 5, 10, 20, 40, 45 } )
	{
		bool there = false;
		for( const wheel::Segment& s : f.segment )
			there = there || s.value == v;
		if( there && ( best < 0 || std::abs( v - bet ) < std::abs( best - bet ) ) )
			best = v;
	}
	return best;
}

/// Whether segment i of `f` is what `result` (with `bet`) asks for.
bool fits( const wheel::Face& f, int i, Result result, int bet )
{
	const int n = f.Count();
	auto at     = [ & ]( int k ) -> const wheel::Segment& { return f.segment[ static_cast< size_t >( ( ( k % n ) + n ) % n ) ]; };
	if( !f.fromFile )
	{
		auto top = []( int v ) { return v == 40 || v == 45; };
		const int b = snappedBet( f, bet );
		switch( result )
		{
		case Result::Jackpot: return top( at( i ).value );
		case Result::NearMiss: return !top( at( i ).value ) && ( top( at( i + 1 ).value ) || top( at( i - 1 ).value ) );
		case Result::Lose: return at( i ).value != b && !top( at( i ).value );
		case Result::Random: return true;
		default: return at( i ).value == b;
		}
	}
	auto marked  = [ & ]( int k ) { return at( k ).mark != wheel::Mark::None; };
	auto jackpot = [ & ]( int k ) { return at( k ).mark == wheel::Mark::Jackpot; };
	switch( result )
	{
	case Result::Win: return marked( i );
	case Result::Jackpot: return jackpot( i );
	case Result::NearMiss: return !marked( i ) && ( jackpot( i + 1 ) || jackpot( i - 1 ) );
	case Result::Lose: return !marked( i );
	case Result::Random: return true;
	default: return at( i ).line == bet;
	}
}

int runWheelCustom( const Perturb& perturb )
{
	std::printf( "\n=== wheel custom: every Result on wheels of 2 to 54, only the marked segments win, fair, C_P\n" );
	const wheel::FileContents prizes = contentsOf( readBytes( fixturePath( "prizes.txt" ) ) );
	struct Wheel
	{
		std::string name;
		std::shared_ptr< const wheel::Face > face;
	};
	std::vector< Wheel > wheels;
	for( int n : { 2, 8, 12, 24, 37, 54 } )
		wheels.push_back( { fmt( "prizes.txt on %d", n ), std::make_shared< const wheel::Face >( wheel::FromFile( prizes, n, wheel::Lines::InOrder, wheel::ShortFile::Repeat, 0 ) ) } );
	for( int n : { 2, 13 } )
		wheels.push_back( { fmt( "the Big Six on %d", n ), std::make_shared< const wheel::Face >( wheel::BigSix( n ) ) } );

	int plans = 0, unsettled = 0, offTarget = 0, wrongKind = 0, wrongOutcome = 0, fellBack = 0, badFall = 0;
	double warpLo = 1e9, warpHi = 0.0;
	std::string warps;
	for( const Wheel& w : wheels )
	{
		const wheel::Face& f = *w.face;
		std::vector< std::pair< Result, int > > asks = { { Result::Random, 0 }, { Result::Win, 0 }, { Result::Jackpot, 0 }, { Result::NearMiss, 0 }, { Result::Lose, 0 } };
		if( f.fromFile )
			asks.insert( asks.end(), { { Result::Fixed, 1 }, { Result::Fixed, 3 }, { Result::Fixed, 99 } } );
		else
			asks.insert( asks.end(), { { Result::Fixed, 1 }, { Result::Fixed, 7 }, { Result::Fixed, 40 } } );
		double lo = 1e9, hi = 0.0;
		for( const auto& ask : asks )
			for( uint32_t seed = 1; seed <= 2; ++seed )
			{
				wheel::Request r;
				r.face      = w.face;
				r.result    = ask.first;
				r.bet       = ask.second;
				r.seed      = seed;
				r.play      = 3;
				r.duration  = 6.0;
				r.stiffness = ClapperFromParam( 0.23f );
				r.paintNow  = 0.3 * seed;
				r.noShift   = perturb.noShift;
				r.markedWinAny     = perturb.markedWinAny;
				r.onePegPerSegment = perturb.onePegPerSegment;
				const wheel::Plan p = wheel::MakePlan( r );
				++plans;
				unsettled += p.sim.settled ? 0 : 1;
				const int drawn = segmentUnderClapper( p, p.playback.duration + 0.5 );
				offTarget += ( drawn != p.wanted || p.Shown() != p.wanted ) ? 1 : 0;
				//A Result nothing on this wheel fits is drawn at random, and only then.
				bool any = false;
				for( int i = 0; i < f.Count(); ++i )
					any = any || fits( f, i, ask.first, ask.second );
				fellBack += p.fellBack ? 1 : 0;
				badFall += p.fellBack == any ? 1 : 0;
				wrongKind += ( !p.fellBack && !fits( f, drawn, ask.first, ask.second ) ) ? 1 : 0;
				const wheel::Segment& s = f.segment[ static_cast< size_t >( ( ( drawn % f.Count() ) + f.Count() ) % f.Count() ) ];
				bool win = false, jackpot = false;
				if( f.fromFile )
				{
					win     = s.mark != wheel::Mark::None;
					jackpot = s.mark == wheel::Mark::Jackpot;
				}
				else
				{
					jackpot = s.value == 40 || s.value == 45;
					win     = s.value == snappedBet( f, ask.second ) || jackpot;
				}
				wrongOutcome += ( p.outcome.win != win || p.outcome.jackpot != jackpot || p.outcome.text != s.board ) ? 1 : 0;
				lo = std::min( lo, p.playback.warp );
				hi = std::max( hi, p.playback.warp );
			}
		warpLo = std::min( warpLo, lo );
		warpHi = std::max( warpHi, hi );
		warps += fmt( " %d:%.2f-%.2f", f.Count(), lo, hi );
	}
	Check( unsettled == 0 && offTarget == 0 && wrongKind == 0 && badFall == 0,
	       fmt( "%d plans on 8 wheels (2-54 segments, a file and the Big Six), every Result: at rest on the segment drawn, read under the clapper as painted (%d not, %d unsettled), "
	            "of the kind asked (%d not); %d asks nothing on the wheel fits, drawn at random, and only those (%d not)",
	            plans, offTarget, unsettled, wrongKind, fellBack, badFall ) );
	Check( wrongOutcome == 0, fmt( "the outcome of each: a file's marked segments win ('*' the jackpot), its others never; the Big Six's as v0.1.1 (its bet's value, the joker, "
	                              "the logo); the board's words the segment's (%d wrong)",
	                              wrongOutcome ) );
	//Every N meets Spin Time as the 54 does (v0.1.1: 0.95-1.65 over 3-12 s).
	Check( warpLo >= 0.85 && warpHi <= 1.30, fmt( "6 s on every wheel, warp %.2f-%.2f (bound 0.85-1.30; v0.1.1's 54 here 1.01-1.06), by segments:%s", warpLo, warpHi, warps.c_str() ) );

	//A file with no markers never wins.
	{
		auto plain = std::make_shared< const wheel::Face >( wheel::FromFile( contentsOf( "A\nB\nC\nD\nE\nF\nG\nH\n" ), 8, wheel::Lines::InOrder, wheel::ShortFile::Repeat, 0 ) );
		int wins = 0, fell = 0, n = 0;
		for( Result result : { Result::Random, Result::Win, Result::Jackpot } )
			for( uint32_t seed = 1; seed <= 4; ++seed )
			{
				wheel::Request r;
				r.face         = plain;
				r.result       = result;
				r.seed         = seed;
				r.duration     = 4.0;
				r.markedWinAny = perturb.markedWinAny;
				const wheel::Plan p = wheel::MakePlan( r );
				wins += p.outcome.win || p.outcome.jackpot ? 1 : 0;
				fell += result != Result::Random && p.fellBack ? 1 : 0;
				++n;
			}
		Check( wins == 0 && fell == 8, fmt( "a file with no markers: %d plays (Random, Win, Jackpot), %d won; Win and Jackpot drawn at random, as nothing fits (%d of 8)", n, wins, fell ) );
	}
	//Fair: each segment 1/N, for every N.
	{
		std::string chis;
		bool fair = true;
		for( int n : { 2, 8, 24, 37, 54 } )
		{
			wheel::Request r;
			r.face       = std::make_shared< const wheel::Face >( wheel::FromFile( prizes, n, wheel::Lines::InOrder, wheel::ShortFile::Repeat, 0 ) );
			r.result     = Result::Random;
			r.biasedDraw = perturb.biasedDraw;
			const long M = std::max( 400L * n, 20000L );
			std::vector< long > count( static_cast< size_t >( n ), 0 );
			for( long k = 0; k < M; ++k )
			{
				r.seed = static_cast< uint32_t >( k / 1000 );
				r.play = static_cast< uint32_t >( k % 1000 );
				++count[ static_cast< size_t >( wheel::Wanted( r ) ) ];
			}
			const double chi = chiSquare( count, std::vector< double >( static_cast< size_t >( n ), static_cast< double >( M ) / n ) );
			fair             = fair && chi < chiSquareCritical( std::max( 1, n - 1 ) ) && *std::min_element( count.begin(), count.end() ) > 0;
			chis += fmt( " %d:%.1f/%.1f", n, chi, chiSquareCritical( std::max( 1, n - 1 ) ) );
		}
		Check( fair, fmt( "Random, at least 400 draws a segment (20,000 in all on the smaller wheels): chi-square / critical by segments%s", chis.c_str() ) );
	}
	//C_P: whole pegs are invisible to the physics for every peg count used.
	{
		int identical = 0, right = 0, tried = 0;
		std::string counts;
		for( int pegs : { 37, 48, 56, 72 } )
		{
			wheel::Release r;
			r.pegs      = pegs;
			r.speed     = 6.0;
			r.phase     = 0.287;
			r.stiffness = 4.0;
			const wheel::Simulation base = wheel::Simulate( r );
			for( long k : { 1L, 7L, static_cast< long >( pegs / 2 ), static_cast< long >( pegs - 1 ) } )
			{
				wheel::Release m = r;
				m.turns          = k;
				const wheel::Simulation s = wheel::Simulate( m );
				const bool same = base.settled && s.phase.size() == base.phase.size() && std::memcmp( s.phase.data(), base.phase.data(), s.phase.size() * sizeof( double ) ) == 0
				                  && std::memcmp( s.clapper.data(), base.clapper.data(), s.clapper.size() * sizeof( double ) ) == 0;
				identical += same ? 1 : 0;
				right += s.gap == static_cast< int >( ( ( base.gap - k ) % pegs + pegs ) % pegs ) ? 1 : 0;
				++tried;
			}
			counts += fmt( " %d", pegs );
		}
		Check( identical == tried && right == tried, fmt( "C_P for%s pegs: turned 1, 7, P/2 and P-1 whole pegs, the phase and the clapper bit-identical (%d of %d), the gap moved by them (%d)",
		                                                counts.c_str(), identical, tried, right ) );
	}
	return Verdict();
}

//---------------------------------------------------------------------------
// --wheel-geometry: equal segments, and every label inside its own.
//---------------------------------------------------------------------------
/// The wheel's canvas (kWheel): the hub at (0, -0.035), 0.46 canvas units a metre.
void wheelPixel( const Rig& rig, double zoom, double mx, double my, double& x, double& y )
{
	x = 0.5 * rig.width + ( 0.46 * mx ) * rig.height * zoom;
	y = 0.5 * rig.height + ( -0.035 + 0.46 * my ) * rig.height * zoom;
}

std::string stressValues()
{
	//Wide letters, digits and $, long lines, markers (which keep clear of the
	//star), short ones, and the reel symbols.
	const char* const lines[] = { "*WWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWW", "$1000000", "%MMMMMMMMMMMMMMMM", "🍒", "FREE DRINK FOR EVERYONE AT THE BAR", "💎", "*7️⃣", "W",
		                          "88888888888888888888", "%$5", "🔔", "MW MW MW MW MW MW", "*JACKPOT", "I", "$20", "🍉" };
	std::string s;
	for( int i = 0; i < 54; ++i )
		s += std::string( lines[ i % 16 ] ) + "\n";
	return s;
}

int runWheelGeometry( const Perturb& perturb )
{
	std::printf( "\n=== wheel geometry: equal segments, and every label and symbol inside its own, from the pixels\n" );
	const std::string path = writeScratch( "geometry.txt", stressValues() );
	for( int n : { 2, 8, 24, 54 } )
	{
		Rig rig;
		if( !rig.Init( 1280, 720 ) )
			return 1;
		rig.plugin.Flags().noLabelShrink  = perturb.noLabelShrink;
		rig.plugin.Flags().segmentsOffset = perturb.segmentsOffByOne ? 1 : 0;
		setGame( rig, Game::MoneyWheel );
		rig.Set( PT_SEGMENTS, static_cast< float >( n ) );
		rig.Set( PT_LINES, static_cast< float >( wheel::Lines::InOrder ) );
		rig.plugin.SetTextParameter( PT_WHEEL_FILE, path.c_str() );
		rig.Render( 2 );
		const double zoom   = ZoomFromParam( rig.plugin.GetFloatParameter( PT_ZOOM ) );
		const double metre  = 0.46 * rig.height * zoom;//pixels a metre
		const double angle0 = rig.plugin.CurrentPlay().wheel.PaintAngle( rig.plugin.PlaybackSeconds() );
		const wheel::Face& face = rig.plugin.CurrentPlay().wheel.WheelFace();

		//The id picture round a circle at 0.6 m: where the segment changes.
		rig.plugin.SetFlatForTest( 2 );
		rig.Render( 1 );
		Floats img = rig.Output();
		const int samples = 8192;
		std::vector< int > id( static_cast< size_t >( samples ) );
		for( int i = 0; i < samples; ++i )
		{
			const double a = 2.0 * kPi * ( i + 0.5 ) / samples;
			double x = 0.0, y = 0.0;
			wheelPixel( rig, zoom, 0.6 * std::cos( a ), 0.6 * std::sin( a ), x, y );
			const size_t at = ( static_cast< size_t >( y ) * rig.width + static_cast< size_t >( x ) ) * 4;
			id[ static_cast< size_t >( i ) ] = static_cast< int >( std::lround( img[ at ] * 64.0f ) );
		}
		std::vector< int > edges;
		for( int i = 0; i < samples; ++i )
			if( id[ static_cast< size_t >( i ) ] != id[ static_cast< size_t >( ( i + samples - 1 ) % samples ) ] )
				edges.push_back( i );
		double worst = 0.0;
		int stepsWrong = 0;
		for( size_t e = 0; e < edges.size(); ++e )
		{
			const int from = edges[ e ], to = edges[ ( e + 1 ) % edges.size() ];
			const double arc = 2.0 * kPi * ( ( to - from + samples ) % samples ) / samples;
			worst            = std::max( worst, std::fabs( arc - 2.0 * kPi / n ) );
			const int j = id[ static_cast< size_t >( from ) ], before = id[ static_cast< size_t >( ( from + samples - 1 ) % samples ) ];
			stepsWrong += ( j - before + n ) % n != 1 ? 1 : 0;
		}
		//Two pixels at 0.6 m, and the sampling's own step, either end.
		const double bound = 2.0 / ( 0.6 * metre ) + 2.0 * 2.0 * kPi / samples;

		//The ink picture: R this segment's label, G a neighbour's reaching in.
		rig.plugin.SetFlatForTest( 3 );
		rig.Render( 1 );
		img = rig.Output();
		const double seg = 2.0 * kPi / n;
		long spill = 0, nearDivider = 0, offBand = 0, inked = 0;
		std::vector< long > perSegment( static_cast< size_t >( n ), 0 );
		double closest = 1e9;
		for( int y = 0; y < rig.height; ++y )
			for( int x = 0; x < rig.width; ++x )
			{
				const float* px = &img[ ( static_cast< size_t >( y ) * rig.width + x ) * 4 ];
				if( px[ 1 ] > 0.5f )
					++spill;
				if( px[ 0 ] < 0.5f )
					continue;
				++inked;
				const double mx = ( ( x + 0.5 - 0.5 * rig.width ) / ( rig.height * zoom ) ) / 0.46;
				const double my = ( ( y + 0.5 - 0.5 * rig.height ) / ( rig.height * zoom ) + 0.035 ) / 0.46;
				const double r  = std::hypot( mx, my );
				const double u  = wrapAngle( std::atan2( my, mx ) - angle0 ) / seg;
				const double f  = u - std::floor( u );
				const int j     = static_cast< int >( std::floor( u ) ) % n;
				if( j >= 0 && j < n )
					++perSegment[ static_cast< size_t >( j ) ];
				const double fromDivider = r * std::sin( std::min( 0.5 * kPi, std::min( f, 1.0 - f ) * seg ) );
				closest = std::min( closest, fromDivider );
				nearDivider += fromDivider < 0.0035 + 1.0 / metre ? 1 : 0;
				offBand += ( r < 0.286 || r > 0.794 ) ? 1 : 0;
			}
		int bare = 0, labelled = 0;
		for( int j = 0; j < n && j < face.Count(); ++j )
		{
			const wheel::Segment& s = face.segment[ static_cast< size_t >( j ) ];
			if( s.symbol == 0 && s.label.empty() )
				continue;
			++labelled;
			bare += perSegment[ static_cast< size_t >( j ) ] < 20 ? 1 : 0;
		}
		std::vector< float > heights;
		for( const wheel::LabelFit& fit : rig.plugin.LabelFitsForTest() )
			if( fit.symbol == 0 && fit.h > 0.0f )
				heights.push_back( fit.h );
		std::sort( heights.begin(), heights.end() );
		const double px1080 = 0.46 * 1080.0 * zoom;
		Check( static_cast< int >( edges.size() ) == n && stepsWrong == 0 && worst <= bound && spill == 0 && nearDivider == 0 && offBand == 0 && bare == 0,
		       fmt( "%d segments: %zu edges round the wheel, each arc within %.4f rad of 2pi/%d (bound %.4f), in order (%d not); %ld ink pixels, none a neighbour's (%ld), none "
		            "within the divider and a pixel (%ld; closest %.4f m), none off the bands (%ld); %d of %d labels and symbols showing; type %.3f-%.3f m (%.0f-%.0f px at 1080p)",
		            n, edges.size(), worst, n, bound, stepsWrong, inked, spill, nearDivider, closest, offBand, labelled - bare, labelled, heights.empty() ? 0.0 : heights.front(),
		            heights.empty() ? 0.0 : heights.back(), heights.empty() ? 0.0 : heights.front() * px1080, heights.empty() ? 0.0 : heights.back() * px1080 ) );
	}
	return Verdict();
}

//===========================================================================
// --over-check: the effect leaves the clip alone where there is no game.
//===========================================================================
int runOver( const Perturb& )
{
	std::printf( "\n=== over: the clip (premultiplied) untouched where there is no game, Mix 0 the clip everywhere, its alpha kept\n" );
	for( const auto& size : { std::pair< int, int > { 640, 360 }, std::pair< int, int > { 320, 180 } } )
	{
		//A card with alpha: the left third transparent, the middle half-clear.
		Floats card = buildCard( size.first, size.second );
		for( int y = 0; y < size.second; ++y )
			for( int x = 0; x < size.first; ++x )
			{
				float* o = &card[ ( static_cast< size_t >( y ) * size.first + x ) * 4 ];
				const float a = x < size.first / 3 ? 0.0f : x < 2 * size.first / 3 ? 0.5f : 1.0f;
				for( int c = 0; c < 3; ++c )
					o[ c ] *= a;
				o[ 3 ] = a;
			}
		for( Game game : { Game::Slots, Game::MoneyWheel } )
		{
			Rig rig( true );
			if( !rig.Init( size.first, size.second, &card ) )
				return 1;
			setGame( rig, game );
			rig.Set( PT_BACKDROP, static_cast< float >( Backdrop::None ) );
			rig.Set( PT_SHOWER, static_cast< float >( ShowerWhen::Off ) );
			rig.Render( 3 );
			const Floats out = rig.Output();
			//Far outside the game: the corner columns of the frame. The round
			//trip through linear (pow 2.2, then 1/2.2) is the only change, a
			//few float ULPs.
			double worst = 0.0;
			for( int y = 0; y < size.second; ++y )
				for( int x : { 0, 1, size.first - 2, size.first - 1 } )
					for( int c = 0; c < 4; ++c )
					{
						const size_t i = ( static_cast< size_t >( y ) * size.first + x ) * 4 + c;
						worst          = std::max( worst, static_cast< double >( std::fabs( out[ i ] - card[ i ] ) ) );
					}
			rig.Set( PT_MIX, 0.0f );
			rig.Render( 1 );
			const Floats mixed = rig.Output();
			double worstMix = 0.0;
			for( size_t i = 0; i < mixed.size(); ++i )
				worstMix = std::max( worstMix, static_cast< double >( std::fabs( mixed[ i ] - card[ i ] ) ) );
			Check( worst < 1e-5 && worstMix < 1e-5, fmt( "%dx%d %s: the frame's edges are the clip, alpha and all, to %.1e; Mix 0 is the clip everywhere to %.1e", size.first, size.second,
			                                          game == Game::Slots ? "slots" : "money wheel", worst, worstMix ) );
		}
	}
	return Verdict();
}

//===========================================================================
// --resize: a shower that is falling when the frame changes size keeps falling.
//===========================================================================
int runResize( const Perturb& )
{
	std::printf( "\n=== resize: mid-shower, 640x360 to 320x180\n" );
	Rig rig;
	if( !rig.Init( 640, 360 ) )
		return 1;
	setGame( rig, Game::ShowerOnly );
	rig.Set( PT_SHOWER, static_cast< float >( ShowerWhen::Always ) );
	rig.Render( 90 );
	const size_t before = rig.plugin.CurrentShower().Pieces().size();
	const long spawned  = rig.plugin.CurrentShower().spawned;
	rig.Resize( 320, 180 );
	rig.Render( 1 );
	const size_t after = rig.plugin.CurrentShower().Pieces().size();
	const Floats img   = rig.Output();
	double ink = 0.0;
	for( size_t i = 3; i < img.size(); i += 4 )
		ink += img[ i ];
	Check( before > 50 && after + 30 >= before && rig.plugin.CurrentShower().spawned >= spawned && glGetError() == GL_NO_ERROR,
	       fmt( "%zu pieces before, %zu after: the shower carried on at the new size, no GL error", before, after ) );
	Check( ink > 0.0, fmt( "the new size draws (alpha summed %.0f)", ink ) );
	return Verdict();
}

//===========================================================================
// --fonts: a font by name, a missing font, a font file.
//===========================================================================
int runFonts( const Perturb& )
{
	std::printf( "\n=== fonts: by name, missing, by file\n" );
	Rig rig;
	if( !rig.Init( 320, 180 ) )
		return 1;
	const std::vector< FontFile >& fonts = InstalledFonts();
	std::string family, path;
	for( const FontFile& f : fonts )
		if( f.family == "Georgia" || f.family == "Helvetica" || ( family.empty() && f.collectionIndex == 0 ) )
		{
			family = f.family;
			path   = f.path;
			if( family == "Georgia" )
				break;
		}
	if( family.empty() )
	{
		Check( false, "no installed font to test with" );
		return Verdict();
	}
	rig.plugin.SetTextParameter( PT_FONT_NAME, family.c_str() );
	rig.Render( 1 );
	Check( rig.plugin.FontFamily() == family, fmt( "Font Name '%s' loads it (%s)", family.c_str(), rig.plugin.FontFamily().c_str() ) );

	//The list's element values are what a host saves for a picked family, so
	//they must follow the name, not the position.
	auto picked = [ & ]( float value ) {
		Rig fresh;
		if( !fresh.Init( 160, 90 ) )
			return std::string( "!" );
		fresh.Set( PT_FONT, value );
		fresh.Render( 1 );
		return fresh.plugin.FontFamily();
	};
	const int pick = FindFontByFamily( family );
	Check( picked( FontValue( pick ) ) == family, fmt( "the dropdown at its value picks %s", family.c_str() ) );
	{
		const unsigned int count = rig.plugin.GetNumParamElements( PT_FONT );
		bool own = count == fonts.size() + 1 && elementValue( rig.plugin, PT_FONT, 0 ) == 0.0f;
		std::vector< std::string > names;
		for( unsigned int e = 1; e < count && e <= fonts.size(); ++e )
		{
			const float value = elementValue( rig.plugin, PT_FONT, e );
			own               = own && value == FontValue( static_cast< int >( e - 1 ) ) && FindFontByValue( value ) == static_cast< int >( e - 1 );
			names.push_back( fonts[ e - 1 ].family );
		}
		Check( own, fmt( "Built-in's list value is 0, and each of the %zu families' is its FontValue and finds it again", fonts.size() ) );
		//Every value under 2^24 is exact in a float; count the families whose
		//name's value was taken, and that moved up.
		const std::vector< uint32_t > values = FontValues( names );
		std::set< uint32_t > distinct( values.begin(), values.end() );
		int moved = 0, exact = 0;
		for( size_t i = 0; i < values.size(); ++i )
		{
			moved += values[ i ] != FontValues( { names[ i ] } )[ 0 ];
			exact += values[ i ] >= kPositionValues && values[ i ] < ( 1u << 24 ) && static_cast< uint32_t >( static_cast< float >( values[ i ] ) ) == values[ i ];
		}
		Check( exact == static_cast< int >( values.size() ) && distinct.size() == values.size(),
		       fmt( "%zu list values, all from %u up (below is old compositions' positions), exact in a float and no two alike; %d moved up past a clash",
		            values.size(), kPositionValues, moved ) );
	}
	const std::vector< uint32_t > alone = FontValues( { "Jackpot Twin" } );
	const std::vector< uint32_t > third = FontValues( { "Aardvark", "Bodoni", "Jackpot Twin" } );
	const std::vector< uint32_t > cased = FontValues( { "jackpot twin" } );
	Check( alone[ 0 ] == third[ 2 ] && alone[ 0 ] == cased[ 0 ], fmt( "the same name, first or third or lower-case: %u, %u, %u", alone[ 0 ], third[ 2 ], cased[ 0 ] ) );
	const std::vector< uint32_t > clash = FontValues( { "Twin", "twin", "TWIN" } );
	Check( clash[ 1 ] == clash[ 0 ] + 1 && clash[ 2 ] == clash[ 0 ] + 2, fmt( "a value already taken moves up one: %u, %u, %u", clash[ 0 ], clash[ 1 ], clash[ 2 ] ) );
	//The arithmetic against its own statement, and against the values Arena
	//7.28.1 saved for Knockout's Didot and Copperplate (the same sum).
	{
		auto folded = []( const std::string& family ) {
			uint32_t h = 2166136261u;
			for( char c : family )
				h = ( h ^ static_cast< unsigned char >( std::tolower( static_cast< unsigned char >( c ) ) ) ) * 16777619u;
			return ( ( h >> 24 ) ^ h ) & 0xFFFFFFu;
		};
		std::vector< std::string > many;
		for( int i = 0; i < 20000; ++i )
			many.push_back( fmt( "Family %d", i ) );
		const std::vector< uint32_t > values = FontValues( many );
		int raised = 0, rule = 0;
		for( const std::string& made : many )
		{
			const uint32_t raw = folded( made ), single = FontValues( { made } )[ 0 ];
			raised += raw < kPositionValues ? 1 : 0;
			rule += single == ( raw < kPositionValues ? raw + kPositionValues : raw ) ? 1 : 0;
		}
		const std::set< uint32_t > distinct( values.begin(), values.end() );
		const bool above = std::all_of( values.begin(), values.end(), []( uint32_t v ) { return v >= kPositionValues && v < ( 1u << 24 ); } );
		Check( rule == 20000 && raised > 0 && above && distinct.size() == values.size(),
		       fmt( "20000 made-up names: each value the folded FNV-1a, the %d that fell among the positions raised past them, no two alike", raised ) );
		Check( FontValues( { "Didot" } )[ 0 ] == 3837474u && FontValues( { "Copperplate" } )[ 0 ] == 10916275u,
		       "Didot and Copperplate get the values Arena 7.28.1 saved for them in Knockout (3837474, 10916275)" );
	}
	const std::string elsewhere = picked( static_cast< float >( FontValues( { "Aardvark", "Bodoni", family } )[ 2 ] ) );
	Check( elsewhere == family, fmt( "a list value saved on a machine with %s listed third picks it here (got '%s')", family.c_str(), elsewhere.c_str() ) );
	const float missing = static_cast< float >( FontValues( { "No Such Typeface" } )[ 0 ] );
	Check( FindFontByValue( missing ) < 0 && picked( missing ).empty(), "a list value from a machine with a family this one lacks: the built-in face" );
	const std::string old = picked( static_cast< float >( pick + 1 ) );
	Check( old == family, fmt( "a v0.2.0 composition's position, %d, still picks %s here, as v0.2.0 read it", pick + 1, family.c_str() ) );
	const std::string past = picked( static_cast< float >( fonts.size() + 5 ) );
	Check( past == fonts.back().family, fmt( "a position past the end of the list is its last font, %s, as v0.2.0 clamped it", fonts.back().family.c_str() ) );

	rig.plugin.SetTextParameter( PT_FONT_NAME, "No Such Typeface" );
	rig.Render( 1 );
	Check( rig.plugin.FontFamily().empty(), "a Font Name not installed here falls back to the built-in face" );
	rig.plugin.SetTextParameter( PT_FONT_FILE, path.c_str() );
	rig.Render( 1 );
	Check( !rig.plugin.FontFamily().empty(), fmt( "Font File %s loads (%s)", path.c_str(), rig.plugin.FontFamily().c_str() ) );
	return Verdict();
}

//===========================================================================
// --state: what carries from play to play.
//===========================================================================
int runState( const Perturb& )
{
	std::printf( "\n=== state: credits, the craps point, the wheels turning on between plays\n" );
	Rig rig;
	if( !rig.Init( 320, 180 ) )
		return 1;
	rig.Set( PT_SPIN_TIME, ParamFromSpinTime( 2.0 ) );
	rig.Set( PT_RESULT, static_cast< float >( Result::Jackpot ) );
	const int credits = rig.plugin.Credits();
	rig.PlayToRest();
	Check( rig.plugin.Credits() == credits - 1 + 200, fmt( "a jackpot on three reels: credits %d -> %d (a credit to play, 200 paid)", credits, rig.plugin.Credits() ) );

	//A pull while the reels run: they carry on from where they are. (Started
	//from the last rest instead, they jumped back a lap or more.)
	{
		rig.Set( PT_RESULT, static_cast< float >( Result::Random ) );
		rig.Press( PT_PLAY );
		rig.Render( 60 );
		double before[ 3 ];
		for( int i = 0; i < 3; ++i )
			before[ i ] = rig.plugin.CurrentPlay().slots.Position( i, rig.plugin.PlaybackSeconds() );
		rig.Press( PT_PLAY );
		rig.Render( 1 );
		double worst = 0.0;
		for( int i = 0; i < 3; ++i )
			worst = std::max( worst, std::fabs( rig.plugin.CurrentPlay().slots.Position( i, rig.plugin.PlaybackSeconds() ) - before[ i ] ) );
		//A frame at the fastest a reel runs (about 60 stops a second) is one stop.
		Check( worst < 1.0, fmt( "slots: Play again mid-spin, no reel moved more than %.2f stops in the frame (a frame's run is under 1)", worst ) );
	}

	setGame( rig, Game::Craps );
	rig.Set( PT_RESULT, static_cast< float >( Result::Fixed ) );
	rig.Set( PT_FIXED_NUMBER, 6.0f );
	rig.Render( 2 );
	rig.PlayToRest();
	const int point = rig.plugin.CrapsPoint();
	rig.PlayToRest();
	const int after = rig.plugin.CrapsPoint();
	Check( point == 6 && after == 0 && rig.plugin.CurrentPlay().Result().win, fmt( "craps: a 6 on the come-out is the point (%d); a 6 again makes it and the puck goes OFF (%d)", point, after ) );

	//The roulette ring turns on from where it was when Play is pressed: no jump.
	setGame( rig, Game::Roulette );
	rig.Set( PT_RESULT, static_cast< float >( Result::Random ) );
	rig.Render( 2 );
	rig.PlayToRest( 20 );
	const double t0 = rig.plugin.PlaybackSeconds();
	const double a0 = rig.plugin.CurrentPlay().roulette.PaintAngle( t0 );
	rig.Press( PT_PLAY );
	rig.Render( 1 );
	const double a1 = rig.plugin.CurrentPlay().roulette.PaintAngle( rig.plugin.PlaybackSeconds() );
	const double step = std::fabs( std::remainder( a1 - a0, 2.0 * kPi ) );
	Check( step < 0.2, fmt( "roulette: across a new Play the ring moved %.3f rad in a frame (it is turned by the croupier's hand, not jumped)", step ) );
	return Verdict();
}

//===========================================================================
// --alpha: what each plugin's alpha means to Resolume. It reads a SOURCE's
// output as straight alpha, and hands an EFFECT its clip premultiplied and
// takes its output premultiplied. Over a clear clip the Over draws the
// source's very picture, premultiplied (the same class, the same uniforms,
// the same shower), so the source's output read as straight -- its colour
// times its alpha, which is what Resolume composites -- must be the Over's,
// on every part-covered pixel, and a clear pixel must carry no colour.
//===========================================================================
int runAlpha( const Perturb& )
{
	std::printf( "\n=== alpha: the source writes straight alpha (its colour times its alpha is the Over's premultiplied output on a clear clip)\n" );
	const int W = 320, H = 180;
	const Floats clear( static_cast< size_t >( W ) * H * 4, 0.0f );
	struct Scene
	{
		const char* name;
		Game game;
		bool pile;///< a shower's pile fading out (Pile turned off), not a play
	};
	const Scene scenes[] = {
		{ "slots", Game::Slots, false },     { "roulette", Game::Roulette, false }, { "money wheel", Game::MoneyWheel, false },
		{ "craps", Game::Craps, false },     { "lottery", Game::Lottery, false },
		{ "the shower's pile, fading (Pile off)", Game::ShowerOnly, true },
	};
	for( const Scene& scene : scenes )
	{
		Rig source( false ), over( true );
		if( !source.Init( W, H ) || !over.Init( W, H, &clear ) )
			return 1;
		for( Rig* rig : { &source, &over } )
		{
			setGame( *rig, scene.game );
			rig->Set( PT_BACKDROP, static_cast< float >( Backdrop::None ) );
			rig->Set( PT_SPIN_TIME, ParamFromSpinTime( 1.0 ) );
			if( !scene.pile )
			{
				rig->Set( PT_SHOWER, static_cast< float >( ShowerWhen::Off ) );
				rig->Render( 2 );
				if( !rig->PlayToRest( 30 ) )
					return 1;
			}
			else
			{
				rig->Render( 1 );
				rig->Press( PT_SHOWER_NOW );
				rig->Render( 180 );
				rig->Set( PT_PILE, 0.0f );
				rig->Render( 12 );
			}
		}
		const Floats s = source.Output(), o = over.Output();
		long edge = 0, darkened = 0, alphaOff = 0, colourInClear = 0;
		double worst = 0.0, worstDark = 0.0;
		for( size_t k = 0; k < s.size(); k += 4 )
		{
			const float a = s[ k + 3 ];
			alphaOff += std::fabs( a - o[ k + 3 ] ) > 1e-5f;
			if( a <= 0.0f )
			{
				colourInClear += std::max( { s[ k ], s[ k + 1 ], s[ k + 2 ] } ) > 0.0f;
				continue;
			}
			if( a <= 0.02f || a >= 0.98f )
				continue;
			++edge;
			bool dark = false;
			for( int c = 0; c < 3; ++c )
			{
				const double shown = static_cast< double >( s[ k + c ] ) * a;//what Resolume composites of a straight pixel
				const double want  = o[ k + c ];
				worst              = std::max( worst, std::fabs( shown - want ) );
				if( shown < want - 2.0 / 255.0 )
				{
					dark      = true;
					worstDark = std::max( worstDark, want - shown );
				}
			}
			darkened += dark;
		}
		Check( edge > 50 && darkened == 0 && worst < 1e-3 && alphaOff == 0 && colourInClear == 0,
		       fmt( "%s, Backdrop None: %ld part-covered pixels; %ld darkened by their own coverage read as straight (worst by %.3f), "
		            "largest difference %.4f; %ld alphas differ from the Over's; %ld clear pixels carry colour",
		            scene.name, edge, darkened, worstDark, worst, alphaOff, colourInClear ) );
	}
	return Verdict();
}

//===========================================================================
// --worker: the planner's thread. Started by the first play planned off the
// render thread, never by a constructor; one for the plugin's life, however
// many plays; joined when the plugin goes. Counted by the OS (pthread
// introspection), not by the plugin, so the old code is measured by the same
// check.
//===========================================================================
std::atomic< int > g_threadsCreated { 0 }, g_threadsEnded { 0 };
pthread_introspection_hook_t g_previousHook = nullptr;

void countThreads( unsigned int event, pthread_t thread, void* address, size_t size )
{
	if( event == PTHREAD_INTROSPECTION_THREAD_CREATE )
		++g_threadsCreated;
	else if( event == PTHREAD_INTROSPECTION_THREAD_TERMINATE )
		++g_threadsEnded;
	if( g_previousHook != nullptr )
		g_previousHook( event, thread, address, size );
}

int runWorker( const Perturb& )
{
	std::printf( "\n=== worker: one planner thread, started by the first play planned off the render thread, joined by the destructor\n" );
	g_previousHook = pthread_introspection_hook_install( countThreads );

	const int before = g_threadsCreated;
	{
		JackpotPlugin source( false ), over( true );
	}
	Check( g_threadsCreated == before, fmt( "two constructors and destructors started %d threads", g_threadsCreated - before ) );

	auto rig = std::make_unique< Rig >();
	if( !rig->Init( 320, 180 ) )
		return 1;
	rig->plugin.SetSynchronousForTest( false );
	setGame( *rig, Game::Roulette );
	rig->Set( PT_SPIN_TIME, ParamFromSpinTime( 1.0 ) );
	rig->Set( PT_SHOWER, static_cast< float >( ShowerWhen::Off ) );
	rig->Render( 10 );
	const int warm = g_threadsCreated, warmEnded = g_threadsEnded;

	//Render (in real time, more or less) until a play starts, or until
	//nothing is being planned.
	auto awaitPlay = [ & ]( int started ) {
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds( 5 );
		while( rig->plugin.PlaysStarted() <= started && std::chrono::steady_clock::now() < deadline )
		{
			rig->Render( 1 );
			std::this_thread::sleep_for( std::chrono::milliseconds( 1 ) );
		}
		return rig->plugin.PlaysStarted() > started;
	};
	auto awaitPlanned = [ & ]() {
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds( 5 );
		while( rig->plugin.PlanPendingForTest() && std::chrono::steady_clock::now() < deadline )
		{
			rig->Render( 1 );
			std::this_thread::sleep_for( std::chrono::milliseconds( 1 ) );
		}
		return !rig->plugin.PlanPendingForTest();
	};

	bool landed = true;
	for( int i = 0; i < 5; ++i )
	{
		const int started = rig->plugin.PlaysStarted();
		rig->Press( PT_PLAY );
		landed = awaitPlay( started ) && landed;
		rig->Render( 5 );
	}
	const int afterFive = g_threadsCreated - warm;
	Check( landed && afterFive == 1, fmt( "five roulette spins, each to its start: %d planner thread%s started", afterFive, afterFive == 1 ? "" : "s" ) );

	//Eight presses on eight frames, each asking for another number, without
	//waiting: each takes the place of the last, and the spin that shows is
	//the last press's.
	rig->Set( PT_RESULT, static_cast< float >( Result::Fixed ) );
	rig->Render( 1 );
	for( int i = 0; i < 8; ++i )
	{
		rig->Set( PT_FIXED_NUMBER, static_cast< float >( 10 + i ) );
		rig->Press( PT_PLAY );
		rig->Render( 1 );
	}
	const bool mashPlanned = awaitPlanned();
	const int shown        = rig->plugin.CurrentPlay().Result().value;
	const int afterMash    = g_threadsCreated - warm;
	Check( mashPlanned && shown == 17 && afterMash == 1,
	       fmt( "eight presses on eight frames (Fixed 10 to 17): the spin playing is the last press's (%d); %d planner thread%s started in all",
	            shown, afterMash, afterMash == 1 ? "" : "s" ) );

	//A new game while a spin is being planned: the spin is dropped.
	setGame( *rig, Game::MoneyWheel );
	rig->Render( 2 );
	const int beforeDrop = rig->plugin.PlaysStarted();
	rig->Press( PT_PLAY );
	rig->Render( 1 );
	setGame( *rig, Game::Craps );
	for( int i = 0; i < 100; ++i )
	{
		rig->Render( 1 );
		std::this_thread::sleep_for( std::chrono::milliseconds( 1 ) );
	}
	Check( rig->plugin.PlaysStarted() == beforeDrop && rig->plugin.CurrentPlay().Idle() && rig->plugin.CurrentGame() == Game::Craps,
	       "a new game while a money wheel spin was being planned: the spin was dropped, and the craps table lies at rest" );

	//The plugin goes while the money wheel is being planned.
	setGame( *rig, Game::MoneyWheel );
	rig->Render( 2 );
	rig->Press( PT_PLAY );
	rig->Render( 1 );
	const bool planning = rig->plugin.PlanPendingForTest();
	const auto start    = std::chrono::steady_clock::now();
	rig.reset();
	const double ms = std::chrono::duration< double, std::milli >( std::chrono::steady_clock::now() - start ).count();
	std::this_thread::sleep_for( std::chrono::milliseconds( 20 ) );
	const int created = g_threadsCreated - warm, ended = g_threadsEnded - warmEnded;
	Check( ms < 50.0 && created == 1 && ended >= created,
	       fmt( "deleted %s (the money wheel): the destructor took %.1f ms; %d planner thread%s started, %d ended",
	            planning ? "mid-plan" : "just after a plan", ms, created, created == 1 ? "" : "s", ended ) );
	(void)pthread_introspection_hook_install( g_previousHook );
	return Verdict();
}

//===========================================================================
// --clock: Resolume's clock. It sends milliseconds and draws every instant two
// or more times; the harness's other checks send seconds and force the unit.
// Here the unit is voted on as in Resolume, against a wall clock the harness
// drives, with each instant drawn three times, a pull begun before the vote is
// in (so it plays across the switch from the wall clock to the host's), the
// shower falling on its jackpot, and the repeat draws spread over the frame or
// bunched at its end.
//===========================================================================
int runClock( const Perturb& )
{
	std::printf( "\n=== clock: each instant drawn three times; the unit voted against the wall clock; a pull across the switch\n" );
	struct Case
	{
		const char* name;
		double hostScale;///< host units per second; 0: SetTime is never called
		double base;     ///< s
		double gap;      ///< wall seconds between the draws of one instant
		double unit;     ///< the scale the vote must settle on (0: none, the wall clock)
	};
	const Case cases[] = {
		{ "milliseconds (Resolume), the repeats 0.3 ms apart", 1000.0, 88113.55, 0.0003, 0.001 },
		{ "milliseconds, the repeats late in the frame (7.75 and 15.5 ms on)", 1000.0, 88113.55, 0.00775, 0.001 },
		{ "seconds (the SDK's header), the repeats 0.3 ms apart", 1.0, 0.0, 0.0003, 1.0 },
		//With no host time, only the wall clock says what an instant is: a
		//draw within kRepeatSeconds (0.5 ms) of the last counted one.
		{ "no SetTime at all (the wall clock), the repeats 0.2 ms apart", 0.0, 0.0, 0.0002, 0.0 },
	};
	const double frame = 1.0 / 60.0;
	for( const Case& c : cases )
	{
		Rig rig;
		if( !rig.Init( 320, 180 ) )
			return 1;
		rig.plugin.SetClockScaleForTest( 0.0 );
		rig.Set( PT_SPIN_TIME, ParamFromSpinTime( 1.0 ) );
		rig.Set( PT_RESULT, static_cast< float >( Result::Jackpot ) );
		int repeatsMoved = 0, repeatsRedrawn = 0, zeroSteps = 0, settledAt = -1;
		double maxStep = 0.0, lastSeconds = -1.0;
		const int frames = 85;
		for( int f = 0; f < frames; ++f )
		{
			if( f == 1 )
				rig.Press( PT_PLAY );
			double firstSeconds = 0.0;
			Floats first;
			for( int r = 0; r < 3; ++r )
			{
				rig.plugin.SetWallClockForTest( f * frame + r * c.gap );
				if( c.hostScale > 0.0 )
					rig.plugin.SetTime( ( c.base + f * frame ) * c.hostScale );
				glBindFramebuffer( GL_FRAMEBUFFER, rig.outputFBO );
				glViewport( 0, 0, 320, 180 );
				glClearColor( 0.0f, 0.0f, 0.0f, 0.0f );
				glClear( GL_COLOR_BUFFER_BIT );
				if( rig.plugin.ProcessOpenGL( &rig.process ) != FF_SUCCESS )
					return 1;
				const double seconds = rig.plugin.PlaybackSeconds();
				if( r == 0 )
				{
					firstSeconds = seconds;
					first        = rig.Output();
					if( f >= 2 && lastSeconds >= 0.0 )
					{
						const double step = seconds - lastSeconds;
						maxStep           = std::max( maxStep, step );
						zeroSteps += step <= 0.0;
					}
					lastSeconds = seconds;
				}
				else
				{
					repeatsMoved += seconds != firstSeconds;
					repeatsRedrawn += rig.Output() != first;
				}
			}
			if( settledAt < 0 && rig.plugin.ClockScale() != 0.0 )
				settledAt = f;
		}
		const bool unitRight = c.unit == 0.0 ? rig.plugin.ClockScale() == 0.0 : rig.plugin.ClockScale() == c.unit && settledAt <= 8;
		const bool landed    = lastSeconds >= rig.plugin.CurrentPlay().Clock().duration && !rig.plugin.CurrentPlay().Idle();
		const bool showered  = !rig.plugin.CurrentShower().Pieces().empty();
		Check( unitRight && repeatsMoved == 0 && repeatsRedrawn == 0 && maxStep <= frame + 1e-6 && zeroSteps <= 1 && landed && showered,
		       fmt( "%s: unit %g%s; %d of %d repeat draws moved the pull, %d drew another picture; the largest step "
		            "%.2f ms (a frame is %.2f), %d frame%s passed no time; %s%s",
		            c.name, rig.plugin.ClockScale(), settledAt >= 0 ? fmt( " from frame %d", settledAt ).c_str() : " (never voted)",
		            repeatsMoved, 2 * frames, repeatsRedrawn, maxStep * 1000.0, frame * 1000.0, zeroSteps, zeroSteps == 1 ? "" : "s",
		            landed ? "landed at Spin Time" : "NOT landed at Spin Time", showered ? ", the shower falling" : ", NO shower" ) );
	}
	return Verdict();
}

//===========================================================================
// --construct: what a constructor costs and touches. Arena 7.29 deinitialises
// a plugin on another thread while instantiating the next, and the SDK's
// prototype is deleted mid-instantiateGL behind a slow constructor. Up to
// 0.2.0 every constructor painted the reel symbols' atlas on the CPU (2.4 MB,
// about 67 ms), and the log folder was made by `mkdir -p '<folder>'` through
// std::system (a shell forked inside the host; a quote in the path ended its
// quoting, so no folder and no log). Its own process, so the first
// constructor timed is the process's first: the one that reads the font list
// the Font dropdown declares (once per process).
//===========================================================================
bool isDirectory( const std::string& path )
{
	struct stat st {};
	return ::stat( path.c_str(), &st ) == 0 && S_ISDIR( st.st_mode );
}

int runConstruct( const Perturb& )
{
	std::printf( "\n=== construct: constructors take microseconds and make nothing on disk; InitGL makes the log folder\n" );
	const char* tmp  = std::getenv( "TMPDIR" );
	std::string base = std::string( tmp && *tmp ? tmp : "/tmp/" );
	if( base.back() != '/' )
		base += '/';
	base += "jptest-construct-XXXXXX";
	std::vector< char > name( base.begin(), base.end() );
	name.push_back( '\0' );
	if( ::mkdtemp( name.data() ) == nullptr )
	{
		Check( false, "could not make a scratch folder" );
		return Verdict();
	}
	const std::string root   = name.data();
	const std::string plain  = root + "/plain/logs";
	const std::string quoted = root + "/Allan's \"show\" Mac/logs";
	::setenv( "POLYHEDRAL_LOG_DIR", plain.c_str(), 1 );

	using Clock     = std::chrono::steady_clock;
	auto elapsed    = []( Clock::time_point from ) { return std::chrono::duration< double, std::milli >( Clock::now() - from ).count(); };
	auto start      = Clock::now();
	auto* first     = new JackpotPlugin( false );
	const double t1 = elapsed( start );
	start           = Clock::now();
	auto* second    = new JackpotPlugin( false );
	const double t2 = elapsed( start );
	start           = Clock::now();
	auto* over      = new JackpotPlugin( true );
	const double t3 = elapsed( start );
	const bool made = isDirectory( root + "/plain" );
	Check( t1 < 250.0, fmt( "the first constructor, which reads the installed fonts' names for the Font list "
	                        "(%zu families, once per process): %.1f ms", InstalledFonts().size(), t1 ) );
	Check( t2 < 1.0 && t3 < 1.0, fmt( "every constructor after it: %.3f ms (SW Jackpot), %.3f ms (SW Jackpot Over), under 1", t2, t3 ) );
	Check( !made, fmt( "the constructors made no folder (the log's is InitGL's): %s", made ? "one was made" : "none" ) );

	::setenv( "POLYHEDRAL_LOG_DIR", quoted.c_str(), 1 );
	FFGLViewportStruct viewport = {};
	viewport.width = viewport.height = 16;
	bool logged                      = false;
	if( first->InitGL( &viewport ) == FF_SUCCESS )
	{
		char day[ 32 ];
		const std::time_t now = std::time( nullptr );
		std::tm local {};
		localtime_r( &now, &local );
		std::strftime( day, sizeof( day ), "%Y-%m-%d", &local );
		std::ifstream in( quoted + "/jackpot." + day + ".log" );
		std::stringstream text;
		text << in.rdbuf();
		logged = text.str().find( "plugin loaded build=" ) != std::string::npos;
		first->DeInitGL();
	}
	Check( isDirectory( quoted ) && logged, "InitGL's first log line made a folder with quotes in its path, and wrote the build line there" );
	delete first;
	delete second;
	delete over;
	std::system( ( "rm -rf '" + root + "'" ).c_str() );
	return Verdict();
}

//===========================================================================
// --glstate: a host with its own state bound gets it back from InitGL, from
// every draw and from DeInitGL, and the picture does not depend on it.
//===========================================================================
struct GLSnapshot
{
	GLint viewport[ 4 ] = {}, vertexArray = 0, arrayBuffer = 0, program = 0, activeUnit = 0, drawFramebuffer = 0,
	      readFramebuffer = 0, renderbuffer = 0, packBuffer = 0, unpackBuffer = 0, blendSrcRGB = 0, blendDstRGB = 0,
	      blendSrcAlpha = 0, blendDstAlpha = 0, packAlignment = 0, unpackAlignment = 0, packRowLength = 0, unpackRowLength = 0,
	      depthFunc = 0;
	GLboolean blend = GL_FALSE, scissor = GL_FALSE, depth = GL_FALSE, cull = GL_FALSE, depthMask = GL_FALSE;
	GLfloat clear[ 4 ] = {}, clearDepth = 0.0f;
	GLint textures[ 10 ] = {};

	static GLSnapshot Take()
	{
		GLSnapshot s;
		glGetIntegerv( GL_VIEWPORT, s.viewport );
		glGetIntegerv( GL_VERTEX_ARRAY_BINDING, &s.vertexArray );
		glGetIntegerv( GL_ARRAY_BUFFER_BINDING, &s.arrayBuffer );
		glGetIntegerv( GL_CURRENT_PROGRAM, &s.program );
		glGetIntegerv( GL_ACTIVE_TEXTURE, &s.activeUnit );
		glGetIntegerv( GL_DRAW_FRAMEBUFFER_BINDING, &s.drawFramebuffer );
		glGetIntegerv( GL_READ_FRAMEBUFFER_BINDING, &s.readFramebuffer );
		glGetIntegerv( GL_RENDERBUFFER_BINDING, &s.renderbuffer );
		glGetIntegerv( GL_PIXEL_PACK_BUFFER_BINDING, &s.packBuffer );
		glGetIntegerv( GL_PIXEL_UNPACK_BUFFER_BINDING, &s.unpackBuffer );
		glGetIntegerv( GL_BLEND_SRC_RGB, &s.blendSrcRGB );
		glGetIntegerv( GL_BLEND_DST_RGB, &s.blendDstRGB );
		glGetIntegerv( GL_BLEND_SRC_ALPHA, &s.blendSrcAlpha );
		glGetIntegerv( GL_BLEND_DST_ALPHA, &s.blendDstAlpha );
		glGetIntegerv( GL_PACK_ALIGNMENT, &s.packAlignment );
		glGetIntegerv( GL_UNPACK_ALIGNMENT, &s.unpackAlignment );
		glGetIntegerv( GL_PACK_ROW_LENGTH, &s.packRowLength );
		glGetIntegerv( GL_UNPACK_ROW_LENGTH, &s.unpackRowLength );
		glGetIntegerv( GL_DEPTH_FUNC, &s.depthFunc );
		glGetBooleanv( GL_DEPTH_WRITEMASK, &s.depthMask );
		glGetFloatv( GL_DEPTH_CLEAR_VALUE, &s.clearDepth );
		s.blend   = glIsEnabled( GL_BLEND );
		s.scissor = glIsEnabled( GL_SCISSOR_TEST );
		s.depth   = glIsEnabled( GL_DEPTH_TEST );
		s.cull    = glIsEnabled( GL_CULL_FACE );
		glGetFloatv( GL_COLOR_CLEAR_VALUE, s.clear );
		for( int u = 0; u < 10; ++u )
		{
			glActiveTexture( static_cast< GLenum >( GL_TEXTURE0 + u ) );
			glGetIntegerv( GL_TEXTURE_BINDING_2D, &s.textures[ u ] );
		}
		glActiveTexture( static_cast< GLenum >( s.activeUnit ) );
		return s;
	}

	/// The names of what differs from `want`, or "" for nothing.
	std::string Differences( const GLSnapshot& want ) const
	{
		std::string out;
		auto field = [ & ]( bool same, const char* name ) {
			if( !same )
				out += std::string( " " ) + name;
		};
		field( std::memcmp( viewport, want.viewport, sizeof viewport ) == 0, "viewport" );
		field( vertexArray == want.vertexArray, "vertex-array" );
		field( arrayBuffer == want.arrayBuffer, "array-buffer" );
		field( program == want.program, "program" );
		field( activeUnit == want.activeUnit, "active-unit" );
		field( drawFramebuffer == want.drawFramebuffer, "draw-framebuffer" );
		field( readFramebuffer == want.readFramebuffer, "read-framebuffer" );
		field( renderbuffer == want.renderbuffer, "renderbuffer" );
		field( packBuffer == want.packBuffer, "pack-buffer" );
		field( unpackBuffer == want.unpackBuffer, "unpack-buffer" );
		field( blend == want.blend && blendSrcRGB == want.blendSrcRGB && blendDstRGB == want.blendDstRGB
		           && blendSrcAlpha == want.blendSrcAlpha && blendDstAlpha == want.blendDstAlpha,
		       "blend" );
		field( scissor == want.scissor, "scissor" );
		field( depth == want.depth, "depth-test" );
		field( depthFunc == want.depthFunc && depthMask == want.depthMask && clearDepth == want.clearDepth, "depth-func-mask-clear" );
		field( cull == want.cull, "cull-face" );
		field( packAlignment == want.packAlignment && packRowLength == want.packRowLength, "pack-alignment" );
		field( unpackAlignment == want.unpackAlignment && unpackRowLength == want.unpackRowLength, "unpack-alignment" );
		field( std::memcmp( clear, want.clear, sizeof clear ) == 0, "clear-colour" );
		for( int u = 0; u < 10; ++u )
			if( textures[ u ] != want.textures[ u ] )
				out += fmt( " texture-unit-%d", u );
		return out;
	}
};

/// A host that keeps its own of everything bound: a vertex array and array
/// buffer, a program, a texture on each of ten units with the sixth active, a
/// renderbuffer, pixel pack and unpack buffers, rows not packed, blending, a
/// scissor that would cut the frame, depth test with a writemask off and its
/// own function and clear depth, culling and a clear colour.
struct HostDirt
{
	GLuint vertexArray = 0, arrayBuffer = 0, program = 0, readFramebuffer = 0, readTexture = 0, packBuffer = 0,
	       unpackBuffer = 0, renderbuffer = 0;
	GLuint textures[ 10 ] = {};

	HostDirt()
	{
		glGenVertexArrays( 1, &vertexArray );
		glGenBuffers( 1, &arrayBuffer );
		glGenBuffers( 1, &packBuffer );
		glGenBuffers( 1, &unpackBuffer );
		glBindBuffer( GL_PIXEL_UNPACK_BUFFER, unpackBuffer );
		glBufferData( GL_PIXEL_UNPACK_BUFFER, 64, nullptr, GL_STATIC_DRAW );
		glBindBuffer( GL_PIXEL_UNPACK_BUFFER, 0 );
		glBindBuffer( GL_PIXEL_PACK_BUFFER, packBuffer );
		glBufferData( GL_PIXEL_PACK_BUFFER, 64, nullptr, GL_STREAM_READ );
		glBindBuffer( GL_PIXEL_PACK_BUFFER, 0 );
		glGenRenderbuffers( 1, &renderbuffer );
		glBindRenderbuffer( GL_RENDERBUFFER, renderbuffer );
		glRenderbufferStorage( GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, 4, 4 );
		glBindRenderbuffer( GL_RENDERBUFFER, 0 );
		glGenTextures( 10, textures );
		const unsigned char texel[ 4 ] = { 9, 99, 199, 255 };
		for( GLuint t : textures )
		{
			glBindTexture( GL_TEXTURE_2D, t );
			glTexImage2D( GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, texel );
		}
		glBindTexture( GL_TEXTURE_2D, 0 );
		readTexture = makeTexture( 4, 4, nullptr );
		glGenFramebuffers( 1, &readFramebuffer );
		glBindFramebuffer( GL_FRAMEBUFFER, readFramebuffer );
		glFramebufferTexture2D( GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, readTexture, 0 );
		glBindFramebuffer( GL_FRAMEBUFFER, 0 );
		const char* vs = "#version 410\nvoid main(){ gl_Position = vec4( 0.0 ); }\n";
		const char* fs = "#version 410\nout vec4 c;\nvoid main(){ c = vec4( 1.0 ); }\n";
		GLuint v = glCreateShader( GL_VERTEX_SHADER ), f = glCreateShader( GL_FRAGMENT_SHADER );
		glShaderSource( v, 1, &vs, nullptr );
		glShaderSource( f, 1, &fs, nullptr );
		glCompileShader( v );
		glCompileShader( f );
		program = glCreateProgram();
		glAttachShader( program, v );
		glAttachShader( program, f );
		glLinkProgram( program );
		glDeleteShader( v );
		glDeleteShader( f );
	}

	~HostDirt()
	{
		Clean( 0 );
		glDeleteVertexArrays( 1, &vertexArray );
		glDeleteBuffers( 1, &arrayBuffer );
		glDeleteBuffers( 1, &packBuffer );
		glDeleteBuffers( 1, &unpackBuffer );
		glDeleteRenderbuffers( 1, &renderbuffer );
		glDeleteTextures( 10, textures );
		glDeleteFramebuffers( 1, &readFramebuffer );
		glDeleteTextures( 1, &readTexture );
		glDeleteProgram( program );
	}

	void Apply( GLuint drawFramebuffer, GLint x, GLint y, GLsizei w, GLsizei h ) const
	{
		glBindFramebuffer( GL_DRAW_FRAMEBUFFER, drawFramebuffer );
		glBindFramebuffer( GL_READ_FRAMEBUFFER, readFramebuffer );
		glBindRenderbuffer( GL_RENDERBUFFER, renderbuffer );
		glViewport( x, y, w, h );
		glBindVertexArray( vertexArray );
		glBindBuffer( GL_ARRAY_BUFFER, arrayBuffer );
		glUseProgram( program );
		for( int u = 0; u < 10; ++u )
		{
			glActiveTexture( static_cast< GLenum >( GL_TEXTURE0 + u ) );
			glBindTexture( GL_TEXTURE_2D, textures[ u ] );
		}
		glActiveTexture( GL_TEXTURE5 );
		glEnable( GL_BLEND );
		glBlendFuncSeparate( GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ZERO );
		glEnable( GL_SCISSOR_TEST );
		glScissor( 0, 0, 40, 30 );
		glEnable( GL_DEPTH_TEST );
		glDepthFunc( GL_GEQUAL );
		glDepthMask( GL_FALSE );
		glClearDepth( 0.25 );
		glEnable( GL_CULL_FACE );
		glClearColor( 0.2f, 0.3f, 0.4f, 0.5f );
		glPixelStorei( GL_PACK_ALIGNMENT, 2 );
		glPixelStorei( GL_UNPACK_ALIGNMENT, 8 );
		glPixelStorei( GL_PACK_ROW_LENGTH, 3 );
		glPixelStorei( GL_UNPACK_ROW_LENGTH, 7 );
		glBindBuffer( GL_PIXEL_PACK_BUFFER, packBuffer );
		glBindBuffer( GL_PIXEL_UNPACK_BUFFER, unpackBuffer );
	}

	/// What the harness's own reads and uploads assume.
	static void Clean( GLuint framebuffer )
	{
		glBindFramebuffer( GL_FRAMEBUFFER, framebuffer );
		glBindRenderbuffer( GL_RENDERBUFFER, 0 );
		glBindVertexArray( 0 );
		glBindBuffer( GL_ARRAY_BUFFER, 0 );
		glUseProgram( 0 );
		for( int u = 9; u >= 0; --u )
		{
			glActiveTexture( static_cast< GLenum >( GL_TEXTURE0 + u ) );
			glBindTexture( GL_TEXTURE_2D, 0 );
		}
		glDisable( GL_BLEND );
		glBlendFuncSeparate( GL_ONE, GL_ZERO, GL_ONE, GL_ZERO );
		glDisable( GL_SCISSOR_TEST );
		glDisable( GL_DEPTH_TEST );
		glDepthFunc( GL_LESS );
		glDepthMask( GL_TRUE );
		glClearDepth( 1.0 );
		glDisable( GL_CULL_FACE );
		glClearColor( 0.0f, 0.0f, 0.0f, 0.0f );
		glPixelStorei( GL_PACK_ALIGNMENT, 4 );
		glPixelStorei( GL_UNPACK_ALIGNMENT, 4 );
		glPixelStorei( GL_PACK_ROW_LENGTH, 0 );
		glPixelStorei( GL_UNPACK_ROW_LENGTH, 0 );
		glBindBuffer( GL_PIXEL_PACK_BUFFER, 0 );
		glBindBuffer( GL_PIXEL_UNPACK_BUFFER, 0 );
	}
};

int runGLState( const Perturb& )
{
	std::printf( "\n=== glstate: a host's own GL state comes back from InitGL, every draw and DeInitGL, and does not change the picture\n" );
	const int W = 320, H = 180;
	//A family to switch to, if this machine has one (a new font is a new atlas upload).
	const float otherFont = InstalledFonts().empty() ? 0.0f : FontValue( 0 );
	for( bool effect : { false, true } )
	{
		const char* name = effect ? "Over" : "source";
		const HostDirt dirt;
		GLuint hostFramebuffer = 0, hostTexture = makeTexture( 8, 8, nullptr );
		glGenFramebuffers( 1, &hostFramebuffer );
		glBindFramebuffer( GL_FRAMEBUFFER, hostFramebuffer );
		glFramebufferTexture2D( GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, hostTexture, 0 );

		//InitGL, with the host's state bound.
		std::string initWrong;
		Rig dirty( effect );
		dirt.Apply( hostFramebuffer, 7, 5, 300, 170 );
		const GLSnapshot beforeInit = GLSnapshot::Take();
		const bool initialised      = dirty.Init( W, H, nullptr, [ & ]() {
			initWrong = GLSnapshot::Take().Differences( beforeInit );
			HostDirt::Clean( 0 );
		} );
		Check( initialised && initWrong.empty(), fmt( "%s, InitGL: everything put back (%s)", name, initWrong.empty() ? "nothing wrong" : ( "wrong:" + initWrong ).c_str() ) );
		Rig clean( effect );
		if( !initialised || !clean.Init( W, H ) )
			return 1;

		//Nine draws with the host's state bound -- a pull, the lottery's drum
		//(its ball texture), a shower (its own framebuffer, depth and blend),
		//a money wheel of 12 (its label texture) and a new font (the atlas) on
		//the way -- against the same nine drawn clean, pixel for pixel; then
		//one more at an offset viewport.
		const int frames = 10;
		int drawsWrong = 0, picturesDiffer = 0;
		std::string drawWrong;
		for( int frame = 0; frame < frames; ++frame )
		{
			for( Rig* rig : { &clean, &dirty } )
			{
				if( frame == 1 )
					rig->Press( PT_PLAY );
				if( frame == 3 )
					setGame( *rig, Game::Lottery );
				if( frame == 4 )
					rig->Press( PT_SHOWER_NOW );
				if( frame == 6 )
				{
					setGame( *rig, Game::MoneyWheel );
					rig->Set( PT_SEGMENTS, 12.0f );
				}
				if( frame == 7 )
					rig->Set( PT_FONT, otherFont );
				rig->plugin.SetTime( frame / 60.0 );
			}
			const bool last = frame == frames - 1;
			if( !last )
			{
				HostDirt::Clean( clean.outputFBO );
				glViewport( 0, 0, W, H );
				glClear( GL_COLOR_BUFFER_BIT );
				if( clean.plugin.ProcessOpenGL( &clean.process ) != FF_SUCCESS )
					return 1;
			}
			HostDirt::Clean( dirty.outputFBO );
			glClear( GL_COLOR_BUFFER_BIT );
			if( !last )
				dirt.Apply( dirty.outputFBO, 0, 0, W, H );
			else
				dirt.Apply( dirty.outputFBO, 7, 5, 300, 170 );
			const GLSnapshot before = GLSnapshot::Take();
			if( dirty.plugin.ProcessOpenGL( &dirty.process ) != FF_SUCCESS )
				return 1;
			const std::string wrong = GLSnapshot::Take().Differences( before );
			HostDirt::Clean( 0 );
			if( !wrong.empty() )
			{
				++drawsWrong;
				if( drawWrong.empty() )
					drawWrong = wrong;
			}
			if( !last && clean.Output() != dirty.Output() )
				++picturesDiffer;
		}
		Check( drawsWrong == 0, fmt( "%s, %d draws (a pull, the lottery, a shower, a wheel of 12, a new font): everything put back (%s)", name, frames,
		                             drawsWrong == 0 ? "nothing wrong" : fmt( "%d wrong:%s", drawsWrong, drawWrong.c_str() ).c_str() ) );
		Check( picturesDiffer == 0, fmt( "%s, the picture drawn over the host's state is the clean one, pixel for pixel "
		                                 "(%d of %d differ)", name, picturesDiffer, frames - 1 ) );
		Check( glGetError() == GL_NO_ERROR, fmt( "%s: no GL error", name ) );

		//DeInitGL, with the host's state bound.
		dirt.Apply( hostFramebuffer, 7, 5, 300, 170 );
		const GLSnapshot beforeDeinit = GLSnapshot::Take();
		dirty.plugin.DeInitGL();
		const std::string deinitWrong = GLSnapshot::Take().Differences( beforeDeinit );
		HostDirt::Clean( 0 );
		Check( deinitWrong.empty(), fmt( "%s, DeInitGL: everything put back (%s)", name, deinitWrong.empty() ? "nothing wrong" : ( "wrong:" + deinitWrong ).c_str() ) );
		glDeleteFramebuffers( 1, &hostFramebuffer );
		glDeleteTextures( 1, &hostTexture );
	}
	return Verdict();
}

//===========================================================================
// --bench
//===========================================================================
int runBench()
{
	struct Size
	{
		int w, h;
		const char* name;
	};
	const Size sizes[] = { { 1280, 720, "720p" }, { 1920, 1080, "1080p" }, { 3840, 2160, "4K" } };
	const Game games[] = { Game::Slots, Game::Roulette, Game::MoneyWheel, Game::Craps, Game::Lottery, Game::ShowerOnly };
	const char* names[] = { "slots", "roulette", "money wheel", "craps", "lottery (49 balls)", "shower (Always)" };
	std::printf( "\n=== bench: ms/frame mid-play (Dark backdrop, a shower falling over the shower row), median of 40 frames\n" );
	for( int g = 0; g < 6; ++g )
		for( const Size& size : sizes )
		{
			Rig rig;
			if( !rig.Init( size.w, size.h ) )
				return 1;
			setGame( rig, games[ g ] );
			rig.Set( PT_SPIN_TIME, ParamFromSpinTime( 12.0 ) );
			if( games[ g ] == Game::ShowerOnly )
				rig.Set( PT_SHOWER, static_cast< float >( ShowerWhen::Always ) );
			rig.Render( 2 );
			rig.Press( PT_PLAY );
			rig.Render( games[ g ] == Game::Lottery ? 300 : 120 );
			glFinish();
			std::vector< double > times;
			for( int f = 0; f < 40; ++f )
			{
				const auto start = std::chrono::steady_clock::now();
				rig.Render( 1 );
				glFinish();
				times.push_back( std::chrono::duration< double, std::milli >( std::chrono::steady_clock::now() - start ).count() );
			}
			std::sort( times.begin(), times.end() );
			std::printf( "  %-20s %-6s median %6.2f ms/frame, worst %6.2f  (%4.1f%% of 60 fps)\n", names[ g ], size.name, times[ 20 ], times.back(), 100.0 * times[ 20 ] / ( 1000.0 / 60.0 ) );
		}
	//jackpot#1: wheels from a file, long labels, in place of the Big Six.
	{
		std::string lines;
		for( int i = 1; i <= 80; ++i )
			lines += ( i % 9 == 0 ? "*" : i % 7 == 0 ? "%" : "" ) + std::string( "WINNER WINNER CHICKEN DINNER " ) + std::to_string( i ) + "\n";
		const std::string path = writeScratch( "bench.txt", lines );
		for( int n : { 54, 24, 12 } )
			for( const Size& size : sizes )
			{
				Rig rig;
				if( !rig.Init( size.w, size.h ) )
					return 1;
				setGame( rig, Game::MoneyWheel );
				rig.Set( PT_SPIN_TIME, ParamFromSpinTime( 12.0 ) );
				rig.Set( PT_SEGMENTS, static_cast< float >( n ) );
				rig.plugin.SetTextParameter( PT_WHEEL_FILE, path.c_str() );
				rig.Render( 2 );
				rig.Press( PT_PLAY );
				rig.Render( 120 );
				glFinish();
				std::vector< double > times;
				for( int f = 0; f < 40; ++f )
				{
					const auto start = std::chrono::steady_clock::now();
					rig.Render( 1 );
					glFinish();
					times.push_back( std::chrono::duration< double, std::milli >( std::chrono::steady_clock::now() - start ).count() );
				}
				std::sort( times.begin(), times.end() );
				std::printf( "  %-20s %-6s median %6.2f ms/frame, worst %6.2f  (%4.1f%% of 60 fps)\n", fmt( "wheel, %d from file", n ).c_str(), size.name, times[ 20 ], times.back(),
				             100.0 * times[ 20 ] / ( 1000.0 / 60.0 ) );
			}
	}
	std::printf( "\n=== bench: planning a play (CPU, on the worker), median of 5\n" );
	for( int g = 1; g < 5; ++g )
	{
		std::vector< double > ms;
		for( uint32_t seed = 1; seed <= 5; ++seed )
		{
			const auto start = std::chrono::steady_clock::now();
			makePlay( games[ g ], 8.0, seed, false );
			ms.push_back( std::chrono::duration< double, std::milli >( std::chrono::steady_clock::now() - start ).count() );
		}
		std::sort( ms.begin(), ms.end() );
		std::printf( "  %-20s median %7.1f ms, worst %7.1f ms\n", names[ g ], ms[ 2 ], ms.back() );
	}
	return 0;
}

//===========================================================================
// The registry, --offline and --negative.
//===========================================================================
const std::vector< CheckEntry >& checks()
{
	static const std::vector< CheckEntry > list = {
		{ "slots", runSlots },       { "nearmiss", runNearMiss },       { "blur", runBlur },
		{ "slots-readback", runSlotsReadback }, { "roulette", runRoulette }, { "roulette-readback", runRouletteReadback },
		{ "wheel", runWheel },       { "wheel-readback", runWheelReadback }, { "wheel-file", runWheelFile },
		{ "wheel-draw", runWheelDraw }, { "wheel-custom", runWheelCustom }, { "wheel-geometry", runWheelGeometry }, { "craps", runCraps },
		{ "lottery", runLottery },   { "shower", runShower },           { "pile", runPile },
		{ "duration", runDuration },
		{ "defaults", runDefaults }, { "names", runNames },             { "determinism", runDeterminism },
		{ "over-check", runOver },   { "resize", runResize },           { "fonts", runFonts },
		{ "state", runState },
		{ "alpha", runAlpha },       { "worker", runWorker },           { "clock", runClock },
		{ "construct", runConstruct }, { "glstate", runGLState },
	};
	return list;
}

/// The checks that need no GL context. The one place that knows which they
/// are -- `--offline` (what CI runs) is everything else's complement.
bool isOffline( const std::string& flag )
{
	static const char* const offline[] = { "slots", "nearmiss", "roulette", "wheel", "wheel-file", "wheel-draw", "wheel-custom", "craps", "lottery", "shower", "pile", "duration", "defaults", "names", "determinism" };
	for( const char* name : offline )
		if( flag == name )
			return true;
	return false;
}

int runNegative( bool offlineOnly = false )
{
	struct Case
	{
		const char* name;
		CheckFn check;
		Perturb perturb;
		const char* what;
	};
	std::vector< Case > cases;
	auto add = [ & ]( const char* name, CheckFn fn, const char* what, std::function< void( Perturb& ) > set ) {
		Perturb p;
		set( p );
		cases.push_back( { name, fn, p, what } );
	};
	add( "roulette", runRoulette, "no pocket shift: the physics' own pocket shows", []( Perturb& p ) { p.noShift = true; } );
	add( "roulette", runRoulette, "the shift reaches the frets (half a pocket): the trajectory is not the same", []( Perturb& p ) { p.fretsSeeShift = true; } );
	add( "roulette", runRoulette, "Random drawn Below( N - 1 ): the last pocket never comes up", []( Perturb& p ) { p.biasedDraw = true; } );
	add( "roulette-readback", runRouletteReadback, "no pocket shift, read from the picture", []( Perturb& p ) { p.noShift = true; } );
	add( "wheel", runWheel, "no segment shift", []( Perturb& p ) { p.noShift = true; } );
	add( "wheel", runWheel, "the pegs turned half a segment: the trajectory is not the same", []( Perturb& p ) { p.pegsSeeShift = true; } );
	add( "wheel", runWheel, "Random drawn Below( 53 )", []( Perturb& p ) { p.biasedDraw = true; } );
	add( "wheel-readback", runWheelReadback, "no segment shift, read from the picture", []( Perturb& p ) { p.noShift = true; } );
	add( "wheel-file", runWheelFile, "a non-ASCII path widened byte by byte, as a narrow fopen reads it", []( Perturb& p ) { p.widenBytes = true; } );
	add( "wheel-file", runWheelFile, "the BOM and CR kept as text, LF the only line end", []( Perturb& p ) { p.keepBomAndCr = true; } );
	add( "wheel-file", runWheelFile, "no markers: a leading * or % is just a character", []( Perturb& p ) { p.noMarkers = true; } );
	add( "wheel-draw", runWheelDraw, "Sattolo's shuffle (j below i, not i + 1): no value ever stays in its place", []( Perturb& p ) { p.sattolo = true; } );
	add( "wheel-draw", runWheelDraw, "the Random lines drawn again for every play", []( Perturb& p ) { p.drawPerSpin = true; } );
	add( "wheel-draw", runWheelDraw, "a new wheel painted the moment a spin ends, before its result is handled (and over it at rest)", []( Perturb& p ) { p.faceSwapAtOnce = true; } );
	add( "wheel-file", runWheelFile, "the file read again whenever its path is set, changed or not", []( Perturb& p ) { p.alwaysReread = true; } );
	add( "wheel-custom", runWheelCustom, "no segment shift on wheels of 2 to 54", []( Perturb& p ) { p.noShift = true; } );
	add( "wheel-custom", runWheelCustom, "Random drawn Below( N - 1 ) on wheels of 2 to 54", []( Perturb& p ) { p.biasedDraw = true; } );
	add( "wheel-custom", runWheelCustom, "every segment of a file wins, marked or not", []( Perturb& p ) { p.markedWinAny = true; } );
	add( "wheel-custom", runWheelCustom, "a peg a segment (P = N): the clapper meets 2 pegs on a wheel of 2", []( Perturb& p ) { p.onePegPerSegment = true; } );
	add( "wheel-geometry", runWheelGeometry, "every label at its largest: no shrinking to fit", []( Perturb& p ) { p.noLabelShrink = true; } );
	add( "wheel-geometry", runWheelGeometry, "the shader told one segment more than the wheel has", []( Perturb& p ) { p.segmentsOffByOne = true; } );
	add( "nearmiss", runNearMiss, "a uniform virtual reel: the near miss is the physical strip's", []( Perturb& p ) { p.uniformVirtual = true; } );
	add( "slots-readback", runSlotsReadback, "the reels drawn one stop on", []( Perturb& p ) { p.reelOffset = true; } );
	add( "blur", runBlur, "scored against the instant, not the shutter", []( Perturb& p ) { p.noBlur = true; } );
	add( "craps", runCraps, "S = identity: the physics' own faces show", []( Perturb& p ) { p.identitySymmetry = true; } );
	add( "lottery", runLottery, "the balls painted as numbered: the physics' own catch shows", []( Perturb& p ) { p.identityPermutation = true; } );
	add( "lottery", runLottery, "Random drawn Below( n - 1 )", []( Perturb& p ) { p.biasedDraw = true; } );
	add( "duration", runDuration, "played at 1x: each game stops when it stops", []( Perturb& p ) { p.noWarp = true; } );
	add( "shower", runShower, "restitution 1.3: a contact adds energy", []( Perturb& p ) { p.superBounce = true; } );
	add( "shower", runShower, "no drag: the fall is ballistic, not the closed form", []( Perturb& p ) { p.noDrag = true; } );
	add( "shower", runShower, "no gyroscopic term: a tumbling chip's angular momentum is not kept", []( Perturb& p ) { p.noGyro = true; } );
	add( "shower", runShower, "a ball's moments of inertia: the coin does not roll like Euler's disk", []( Perturb& p ) { p.ballInertia = true; } );
	add( "pile", runPile, "no ageing: nothing fades for its age or a full pool, so the pile never clears and the pool fills", []( Perturb& p ) { p.noAgeing = true; } );
	add( "pile", runPile, "no edge in z: a piece rolls off the back of the table and on for ever", []( Perturb& p ) { p.noEdgeCull = true; } );
	add( "pile", runPile, "no rebuild: the height field only rises, and a gone pile is still there to land on", []( Perturb& p ) { p.noRebuild = true; } );
	add( "defaults", runDefaults, "expect the default game to be roulette", []( Perturb& p ) { p.defaultsShifted = true; } );
	add( "determinism", runDeterminism, "expect seeds 3 and 4 to agree", []( Perturb& p ) { p.determinismSeeds = true; } );

	if( offlineOnly )
		cases.erase( std::remove_if( cases.begin(), cases.end(), []( const Case& c ) { return !isOffline( c.name ); } ), cases.end() );

	int unfalsifiable = 0;
	for( const Case& c : cases )
	{
		std::printf( "\n=== negative control: %s -- %s\n", c.name, c.what );
		const int before = g_failures;
		g_failures       = 0;
		c.check( c.perturb );
		const int observed = g_failures;
		g_failures         = before;
		if( observed > 0 )
			std::printf( "  ok    %s failed %d check%s, as it must\n", c.name, observed, observed == 1 ? "" : "s" );
		else
		{
			std::printf( "  FAIL  %s PASSED against a wrong model -- it cannot fail, so it is not a check\n", c.name );
			++unfalsifiable;
		}
	}
	std::printf( "\nnegative controls: %zu wrong models, %d of them undetected\n", cases.size(), unfalsifiable );
	std::printf( "\n  %s\n", unfalsifiable == 0 ? "PASS" : "FAIL" );
	return unfalsifiable == 0 ? 0 : 1;
}

std::string describePlay( const JackpotPlugin& plugin )
{
	const Play& play = plugin.CurrentPlay();
	const Outcome& o = play.Result();
	return fmt( "%s%s%s, natural %.2f s, warp %.2f", o.text.c_str(), o.jackpot ? " (JACKPOT)" : o.win ? " (win)" : "",
	            o.nearMiss ? " (near miss)" : "", play.Clock().natural, play.Clock().warp );
}
} // namespace

//---------------------------------------------------------------------------
int main( int argc, char** argv )
{
	std::string outPath = "/tmp/jackpot.png";
	std::vector< std::string > settings;
	int width = 1280, height = 720, frames = -1;
	std::vector< int > plays;
	bool effect = false;
	std::string mode, scriptPath;
	int filmFrames = -1;
	int repeats    = 1;
	bool hostMs    = false;

	for( int i = 1; i < argc; ++i )
	{
		const std::string argument = argv[ i ];
		const bool hasNext         = i + 1 < argc;
		if( argument == "--help" || argument == "-h" )
		{
			std::printf( "jptest -- render Jackpot offline and measure its games\n\n"
			             "  --out PATH        render and write a PNG (default /tmp/jackpot.png)\n"
			             "  --over            the Over effect, on the harness's card\n"
			             "  --size WxH        render size (default 1280x720)\n"
			             "  --frames N        frames of 60 fps before reading back (default: one play to rest)\n"
			             "  --play N          press Play on frame N. Repeatable. (default: frame 0)\n"
			             "  --set \"Name=V\"    set a parameter by its display name; an option by\n"
			             "                    its index or its name. Repeatable.\n"
			             "  --list            every parameter and its default\n"
			             "  --pipe            raw RGBA frames in (Over) and out\n"
			             "  --film N          N frames, raw RGBA on stdout\n"
			             "  --script PATH     cues for --pipe/--film: 'frame Name value'\n"
			             "  --repeat N        draw every instant N times at the same host time, as\n"
			             "                    Resolume does (output, preview, thumbnails)\n"
			             "  --host-ms         SetTime in milliseconds, as Resolume sends them, the unit\n"
			             "                    voted on against a wall clock the harness drives\n\n"
			             "  --shaders --out DIR   every program as compiled, written out and through the driver\n\n"
			             "  checks: --slots --nearmiss --blur --slots-readback --roulette --roulette-readback\n"
			             "          --wheel --wheel-readback --wheel-file --wheel-draw --wheel-custom --wheel-geometry\n"
			             "          --craps --lottery --shower --pile --duration --defaults\n"
			             "          --names --determinism --over-check --resize --fonts --state --negative --bench\n"
			             "          --alpha --worker --clock --glstate\n"
			             "  --construct       the constructor's cost and its disk (its own process: run it alone)\n"
			             "  --offline         the checks and negative controls that need no GL context\n" );
			return 0;
		}
		else if( argument == "--out" && hasNext )
			outPath = argv[ ++i ];
		else if( argument == "--set" && hasNext )
			settings.push_back( argv[ ++i ] );
		else if( argument == "--frames" && hasNext )
			frames = std::atoi( argv[ ++i ] );
		else if( argument == "--play" && hasNext )
			plays.push_back( std::atoi( argv[ ++i ] ) );
		else if( argument == "--over" )
			effect = true;
		else if( argument == "--pipe" )
			mode = "pipe";
		else if( argument == "--film" && hasNext )
		{
			mode       = "pipe";
			filmFrames = std::max( 1, std::atoi( argv[ ++i ] ) );
		}
		else if( argument == "--script" && hasNext )
			scriptPath = argv[ ++i ];
		else if( argument == "--repeat" && hasNext )
			repeats = std::max( 1, std::atoi( argv[ ++i ] ) );
		else if( argument == "--host-ms" )
			hostMs = true;
		else if( argument == "--list" )
			mode = "list";
		else if( argument == "--size" && hasNext )
		{
			const std::string value = argv[ ++i ];
			const size_t cross      = value.find( 'x' );
			if( cross != std::string::npos )
			{
				width  = std::atoi( value.substr( 0, cross ).c_str() );
				height = std::atoi( value.substr( cross + 1 ).c_str() );
			}
		}
		else if( argument.rfind( "--", 0 ) == 0 )
			mode = argument.substr( 2 );
		else
		{
			std::fprintf( stderr, "unknown argument '%s' (try --help)\n", argument.c_str() );
			return 2;
		}
	}

	if( mode == "shaders" )
	{
		//Every program exactly as the plugin compiles it, for tools/glslc.sh.
		const std::string dir = outPath;
		for( const shaders::Program& program : shaders::Programs() )
		{
			std::ofstream( dir + "/" + program.name + ".vert" ) << program.vertex;
			std::ofstream( dir + "/" + program.name + ".frag" ) << program.fragment;
		}
		std::printf( "wrote %zu programs to %s\n", shaders::Programs().size(), dir.c_str() );
		//And each through this machine's driver, with its log on a failure.
		CGLContextObj context = createContext();
		if( context == nullptr )
			return 1;
		int failed = 0;
		for( const shaders::Program& program : shaders::Programs() )
		{
			auto compile = [ & ]( GLenum type, const std::string& text, const char* what ) {
				const GLuint shader = glCreateShader( type );
				const char* source  = text.c_str();
				glShaderSource( shader, 1, &source, nullptr );
				glCompileShader( shader );
				GLint ok = 0;
				glGetShaderiv( shader, GL_COMPILE_STATUS, &ok );
				if( !ok )
				{
					char log[ 4096 ] = {};
					glGetShaderInfoLog( shader, sizeof( log ), nullptr, log );
					std::printf( "  FAIL  %s %s:\n%s\n", program.name, what, log );
					++failed;
				}
				return shader;
			};
			const GLuint vs = compile( GL_VERTEX_SHADER, program.vertex, "vertex" );
			const GLuint fs = compile( GL_FRAGMENT_SHADER, program.fragment, "fragment" );
			const GLuint linked = glCreateProgram();
			glAttachShader( linked, vs );
			glAttachShader( linked, fs );
			glLinkProgram( linked );
			GLint ok = 0;
			glGetProgramiv( linked, GL_LINK_STATUS, &ok );
			if( !ok )
			{
				char log[ 4096 ] = {};
				glGetProgramInfoLog( linked, sizeof( log ), nullptr, log );
				std::printf( "  FAIL  %s link:\n%s\n", program.name, log );
				++failed;
			}
			else
				std::printf( "  ok    %s\n", program.name );
			glDeleteProgram( linked );
			glDeleteShader( vs );
			glDeleteShader( fs );
		}
		CGLSetCurrentContext( nullptr );
		CGLDestroyContext( context );
		return failed == 0 ? 0 : 1;
	}

	if( mode == "list" )
	{
		JackpotPlugin plugin( effect );
		std::printf( "%-3s %-18s %-9s %s\n", "id", "name", "kind", "default" );
		for( const NamedParameter& parameter : listParameters( plugin ) )
			std::printf( "%-3u %-18s %-9s %.4f\n", parameter.index, parameter.name.c_str(), parameter.kind.c_str(),
			             parameter.value );
		return 0;
	}

	//A reader that hangs up must end --pipe/--film with exit 1 and a message,
	//not SIGPIPE's silent 141: ignored here, the write fails with EPIPE.
	std::signal( SIGPIPE, SIG_IGN );

	if( mode == "offline" )
	{
		//No context at all: this is what a runner with no accelerated GL can
		//run. The skip is loud, so a green run is not read as one that
		//checked the shaders against a driver.
		int failed = 0;
		for( const CheckEntry& check : checks() )
			if( isOffline( check.flag ) )
			{
				g_failures = 0;
				failed |= check.run( Perturb {} );
			}
		failed |= runNegative( true );
		std::printf( "\n  offline: the checks that need no GL context. The shader and pixel checks were NOT run --\n"
		             "  tools/verify.sh runs them against a real driver, at 320x180 and above.\n"
		             "\n  %s\n", failed == 0 ? "PASS" : "FAIL" );
		return failed == 0 ? 0 : 1;
	}

	CGLContextObj context = createContext();
	if( context == nullptr )
	{
		std::fprintf( stderr, "could not create an OpenGL 4.1 core context\n" );
		return 1;
	}

	int result = 0;
	bool ran   = false;
	for( const CheckEntry& check : checks() )
		if( mode == check.flag )
		{
			result = check.run( Perturb {} );
			ran    = true;
		}

	if( ran )
		;
	else if( mode == "pipe" )
		result = runPipe( effect, width, height, scriptPath, filmFrames, settings, plays, repeats, hostMs );
	else if( mode == "negative" )
		result = runNegative();
	else if( mode == "bench" )
		result = runBench();
	else if( !mode.empty() )
	{
		std::fprintf( stderr, "unknown mode --%s (try --help)\n", mode.c_str() );
		result = 2;
	}
	else
	{
		Rig rig( effect );
		rig.repeats          = repeats;
		rig.hostMilliseconds = hostMs;
		if( !rig.Init( width, height ) )
			result = 1;
		else
		{
			for( const std::string& setting : settings )
			{
				std::string error;
				if( !applySetting( rig.plugin, setting, error ) )
				{
					std::fprintf( stderr, "--set %s: %s\n", setting.c_str(), error.c_str() );
					return 2;
				}
			}
			if( plays.empty() )
				plays.push_back( 0 );
			int total = frames;
			if( total < 0 )
				total = plays.back() + 1;
			for( int f = 0; f < std::max( total, 1 ) && result == 0; ++f )
			{
				if( std::find( plays.begin(), plays.end(), f ) != plays.end() )
					rig.Press( PT_PLAY );
				if( !rig.Render( 1 ) )
					result = 1;
			}
			//One play to rest: the frame it started on, then its length.
			if( frames < 0 && result == 0 )
				result = rig.Render( static_cast< int >( std::ceil( rig.plugin.CurrentPlay().Clock().duration * 60.0 ) ) + 2 ) ? 0 : 1;
			if( result == 0 )
			{
				if( writePng( outPath, width, height, rig.Output() ) )
					std::printf( "wrote %s -- %dx%d, %d frames; %s\n", outPath.c_str(), width, height, rig.frame,
					             describePlay( rig.plugin ).c_str() );
				else
					result = 1;
			}
		}
	}

	CGLSetCurrentContext( nullptr );
	CGLDestroyContext( context );
	return result;
}
