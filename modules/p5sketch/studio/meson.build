# Studio (editor) web page for the p5sketch module

p5sketch_studio_data = [
    'studio.html',
    'studio.js',
    'studio.css',
]
foreach f : p5sketch_studio_data
    fs.copyfile(f)
endforeach
install_data(p5sketch_studio_data, install_dir: mod_install_dir / 'studio')
