
sigfm_sources = ['sigfm.cpp']

opencv = dependency('opencv4', required: false)
if not opencv.found()
  opencv = dependency('opencv5', required: false)
endif
if not opencv.found()
  opencv = dependency('opencv', required: true)
endif
doctest = dependency('doctest', required: true, version: ['>=2.0.0', '<3.0.0'])

libsigfm = static_library('sigfm',
        sigfm_sources,
        dependencies: [opencv],
)
sigfm_tests = executable('sigfm-tests', ['./tests.cpp'], dependencies: [doctest, opencv], link_with: [libsigfm])
