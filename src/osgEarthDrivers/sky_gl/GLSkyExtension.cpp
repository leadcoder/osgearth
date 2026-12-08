/* osgEarth
 * Copyright 2025 Pelican Mapping
 * MIT License
 */
#include "GLSkyOptions"
#include "GLSkyNode"
#include <osg/Camera>
#include <osg/View>
#include <osgDB/FileNameUtils>
#include <osgEarth/Map>
#include <osgEarth/MapNode>
#include <osgEarth/NodeUtils>
#include <osgEarth/Sky>
#include <osgEarth/ExampleResources>

#define LC "[GLSkyDriver] "

using namespace osgEarth;
using namespace osgEarth::Util;

namespace osgEarth { namespace GLSky
{
    class GLSkyExtension : 
        public Extension,
        public ExtensionInterface<MapNode>,
        public ExtensionInterface<osg::View>,
        public SkyNodeFactory,
        public GLSkyOptions
    {
    public:
        META_OE_Extension( osgEarth, GLSkyExtension, sky_gl );

        GLSkyExtension() { }
        GLSkyExtension(const GLSkyOptions& options);

        const ConfigOptions& getConfigOptions() const { return *this; }

    public: // ExtensionInterface<MapNode>

        bool connect( MapNode* );
        bool disconnect( MapNode* );

    public: // ExtensionInterface<osg::View>

        bool connect( osg::View* );
        bool disconnect( osg::View* ) { return true; }

    public: // SkyNodeFactory

        SkyNode* createSkyNode();

    protected:
        virtual ~GLSkyExtension() { }

        osg::observer_ptr<SkyNode> _skyNode;  // owned by the scene graph once inserted (no reference cycle)
        osg::ref_ptr<SkyNode> _pendingSky;    // owned here until the map has a parent to insert above
        osg::observer_ptr<MapNode> _mapNode;
    };

    REGISTER_OSGEARTH_EXTENSION( osgearth_sky_gl, GLSkyExtension );
    
} } // namespace


#undef  LC
#define LC "[GLSky] "

using namespace osgEarth::GLSky;


GLSkyExtension::GLSkyExtension(const GLSkyOptions& options) :
GLSkyOptions(options)
{
    //nop
}

//! Creates the sky and inserts it as the map's parent. The scene graph owns the inserted sky; this extension
//! (owned by the MapNode) only observes it, so there is no map -> extension -> sky -> map reference cycle that
//! would keep a replaced map alive. A map without a parent yet keeps the sky pending until connect(osg::View*).
bool
GLSkyExtension::connect(MapNode* mapNode)
{
    osg::ref_ptr<SkyNode> sky = createSkyNode();

    // Projected map? Set up a reference point at the center of the map
    if (mapNode->getMapSRS()->isProjected())
    {
        GeoPoint refPoint = 
            mapNode->getMap()->getProfile()->getExtent().getCentroid();
        sky->setReferencePoint(refPoint);
    }

    _skyNode = sky;
    _mapNode = mapNode;
    if (mapNode->getNumParents() > 0)
        osgEarth::insertParent(sky.get(), mapNode);
    else
        _pendingSky = sky; // no cycle yet: the sky does not reference the map until inserted
    return true;
}

//! Removes the inserted sky group, keeping the map and its other parents.
bool
GLSkyExtension::disconnect(MapNode* mapNode)
{
    osg::ref_ptr<SkyNode> sky;
    if (_skyNode.lock(sky) && !_pendingSky.valid())
        osgEarth::removeGroup(sky.get());
    _pendingSky = nullptr;
    _skyNode = nullptr;
    _mapNode = nullptr;
    return true;
}

//! Attaches the sky's light to the view; first inserts a pending sky if the map now has a parent.
bool
GLSkyExtension::connect(osg::View* view)
{
    osg::ref_ptr<SkyNode> sky;
    if ( view && _skyNode.lock(sky) )
    {
        osg::ref_ptr<MapNode> mapNode;
        if (_pendingSky.valid() && _mapNode.lock(mapNode) && mapNode->getNumParents() > 0)
        {
            osgEarth::insertParent(sky.get(), mapNode.get());
            _pendingSky = nullptr;
        }
        sky->attach( view, 0 );
    }
    return true;
}

SkyNode*
GLSkyExtension::createSkyNode()
{
    GLSkyNode* sky = new GLSkyNode(*this);
    return sky;
}
