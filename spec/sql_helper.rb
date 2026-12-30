require 'tmpdir'
require 'open3'
require 'timeout'

module SqlHelper
  def self.included(group)
    group.around do |example|
      Dir.mktmpdir do |dir|
        @file = File.join(dir, 'sql.db')
        example.run
      end
    end
  end

  def execute(text, error: nil)
    out, err, status = Open3.capture3('./tuplephant', '--sql', @file, stdin_data: text)
    expect(status.success?).to eq(error.nil?), [out, err].join("\n")
    expect(err).to(error ? include(error) : eq(''))
    out.lines(chomp: true)
  end

  def session
    Open3.popen2e('./tuplephant', '--sql', @file) do |input, output, process|
      Timeout.timeout(5) { yield input, output, process }
    ensure
      input.close unless input.closed?
    end
  end
end
