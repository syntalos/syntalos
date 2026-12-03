# Stage (sketch display) web page for the p5sketch module

p5sketch_stage_data = [
    'stage.html',
    'syntalos-bridge.js',
    'frame-socket.js',
    'default-sketch.js',
]
foreach f : p5sketch_stage_data
    fs.copyfile(f)
endforeach
install_data(p5sketch_stage_data, install_dir: mod_install_dir / 'stage')
