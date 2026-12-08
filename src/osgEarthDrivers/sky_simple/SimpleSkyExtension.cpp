/* osgEarth
 * Copyright 2025 Pelican Mapping
 * MIT License
 */
#include "SimpleSkyOptions"
#include "SimpleSkyNode"
#include <osgDB/FileNameUtils>
#include <osgEarth/Map>
#include <osgEarth/MapNode>
#include <osgEarth/NodeUtils>
#include <osgEarth/ExampleResources>

#define LC "[SimpleSkyDriver] "

using namespace osgEarth::Util;

namespace osgEarth { namespace SimpleSky
{
    class SimpleSkyExtension : public Extension,
        public ExtensionInterface<MapNode>,
        public ExtensionInterface<osg::View>,
        public SimpleSkyOptions,
        public SkyNodeFactory
    {
    public:
        META_OE_Extension(osgEarth, SimpleSkyExtension, simple_sky);

        // CTORs
        SimpleSkyExtension() { }

        SimpleSkyExtension(const ConfigOptions& options) :
            SimpleSkyOptions(options) { }

    public: // Extension

        const ConfigOptions& getConfigOptions() const { return *this; }


    public: // ExtensionInterface<MapNode>

        //! Creates the sky and inserts it as the map's parent. The scene graph owns the inserted sky; this
        //! extension (owned by the MapNode) only observes it, so there is no map -> extension -> sky -> map
        //! reference cycle that would keep a replaced map alive. A map without a parent yet keeps the sky
        //! pending until connect(osg::View*).
        bool connect(MapNode* mapNode) override
        {
            osg::ref_ptr<SkyNode> sky = createSkyNode();
            if (mapNode->getMapSRS()->isProjected())
            {
                GeoPoint refPoint = 
                    mapNode->getMap()->getProfile()->getExtent().getCentroid();
                sky->setReferencePoint(refPoint);
            }
            _skynode = sky;
            _mapNode = mapNode;
            if (mapNode->getNumParents() > 0)
                osgEarth::insertParent(sky.get(), mapNode);
            else
                _pendingSky = sky; // no cycle yet: the sky does not reference the map until inserted
            return true;
        }

        //! Removes the inserted sky group, keeping the map and its other parents.
        bool disconnect(MapNode* mapNode) override
        {
            osg::ref_ptr<SkyNode> sky;
            if (_skynode.lock(sky) && !_pendingSky.valid())
                osgEarth::removeGroup(sky.get());
            _pendingSky = nullptr;
            _skynode = nullptr;
            _mapNode = nullptr;
            return true;
        }

    public: // ExtensionInterface<osg::View>

        //! Attaches the sky's light to the view; first inserts a pending sky if the map now has a parent.
        bool connect(osg::View* view) override
        {
            osg::ref_ptr<SkyNode> sky;
            if (view && _skynode.lock(sky))
            {
                osg::ref_ptr<MapNode> mapNode;
                if (_pendingSky.valid() && _mapNode.lock(mapNode) && mapNode->getNumParents() > 0)
                {
                    osgEarth::insertParent(sky.get(), mapNode.get());
                    _pendingSky = nullptr;
                }
                sky->attach(view, 0);
            }
            return true;
        }

        bool disconnect(osg::View* view) override
        {
            //todo
            return true;
        }

    public: // SkyNodeFactory

        SkyNode* createSkyNode() override {
            return new SimpleSkyNode(*this);
        }


    protected: // Object

        // DTOR
        virtual ~SimpleSkyExtension() { }


    private:
        osg::observer_ptr<SkyNode> _skynode;  // owned by the scene graph once inserted
        osg::ref_ptr<SkyNode> _pendingSky;    // owned here until the map has a parent to insert above
        osg::observer_ptr<MapNode> _mapNode;
    };

    REGISTER_OSGEARTH_EXTENSION(osgearth_sky_simple, SimpleSkyExtension)

} } // namespace osgEarth::SimpleSky
